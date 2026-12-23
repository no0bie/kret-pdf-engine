#!/usr/bin/env python3
"""End-to-end test suite for AcroForm editing, incremental saving,
and PDF digital signature verification & signing (cross-checked with Poppler pdfsig)."""
import ctypes
import os
import subprocess
import sys
import tempfile

SO_PATH = sys.argv[1] if len(sys.argv) > 1 else "build/libkret_pdf_engine.so"


class BpRenderOpts(ctypes.Structure):
    _fields_ = [
        ("num_threads", ctypes.c_int),
        ("use_viewport", ctypes.c_int),
        ("vx0", ctypes.c_double), ("vy0", ctypes.c_double),
        ("vx1", ctypes.c_double), ("vy1", ctypes.c_double),
        ("bg_rgba", ctypes.c_uint32),
        ("font_dir", ctypes.c_char_p),
    ]


class BpFormField(ctypes.Structure):
    _fields_ = [
        ("name", ctypes.c_char_p),
        ("type", ctypes.c_int),
        ("value", ctypes.c_char_p),
        ("on_state", ctypes.c_char_p),
        ("options", ctypes.POINTER(ctypes.c_char_p)),
        ("option_count", ctypes.c_int),
        ("flags", ctypes.c_uint32),
        ("page_idx", ctypes.c_int),
        ("x0", ctypes.c_double), ("y0", ctypes.c_double),
        ("x1", ctypes.c_double), ("y1", ctypes.c_double),
        ("obj_num", ctypes.c_int),
    ]


class BpSigInfo(ctypes.Structure):
    _fields_ = [
        ("field_name", ctypes.c_char_p),
        ("sub_filter", ctypes.c_char_p),
        ("signer_name", ctypes.c_char_p),
        ("signer_email", ctypes.c_char_p),
        ("issuer_name", ctypes.c_char_p),
        ("reason", ctypes.c_char_p),
        ("location", ctypes.c_char_p),
        ("signing_time", ctypes.c_char_p),
        ("status", ctypes.c_int),
        ("covers_whole_doc", ctypes.c_int),
        ("cert_expired", ctypes.c_int),
        ("cert_self_signed", ctypes.c_int),
        ("byte_range", ctypes.c_int64 * 4),
        ("detail", ctypes.c_char * 256),
    ]


class BpSignOpts(ctypes.Structure):
    _fields_ = [
        ("field_name", ctypes.c_char_p),
        ("reason", ctypes.c_char_p),
        ("location", ctypes.c_char_p),
        ("contact_info", ctypes.c_char_p),
        ("cert_pem_path", ctypes.c_char_p),
        ("key_pem_path", ctypes.c_char_p),
        ("chain_pem_path", ctypes.c_char_p),
        ("p12_path", ctypes.c_char_p),
        ("key_password", ctypes.c_char_p),
        ("visible", ctypes.c_int),
        ("page_idx", ctypes.c_int),
        ("x0", ctypes.c_double), ("y0", ctypes.c_double),
        ("x1", ctypes.c_double), ("y1", ctypes.c_double),
        ("header_label", ctypes.c_char_p),
        ("sig_image_rgba", ctypes.c_char_p),
        ("sig_image_w", ctypes.c_int),
        ("sig_image_h", ctypes.c_int),
        ("certify_mdp", ctypes.c_int),
        ("show_email", ctypes.c_int),
        ("hide_watermark", ctypes.c_int),
    ]


class BpDigitalIdOpts(ctypes.Structure):
    _fields_ = [
        ("common_name", ctypes.c_char_p),
        ("email", ctypes.c_char_p),
        ("organization", ctypes.c_char_p),
        ("org_unit", ctypes.c_char_p),
        ("country", ctypes.c_char_p),
        ("key_bits", ctypes.c_int),
        ("validity_days", ctypes.c_int),
        ("password", ctypes.c_char_p),
    ]


BP_FIELD_TEXT = 1
BP_FIELD_CHECKBOX = 2
BP_FIELD_RADIO = 3
BP_FIELD_CHOICE = 5
BP_FIELD_SIGNATURE = 6

BP_SIG_VALID = 0
BP_SIG_VALID_UNTRUSTED = 1
BP_SIG_INVALID_DIGEST = 2


def load_lib(path):
    lib = ctypes.CDLL(path)
    lib.bp_open_file.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]
    lib.bp_open_file.restype = ctypes.c_void_p
    lib.bp_close.argtypes = [ctypes.c_void_p]
    lib.bp_render_page.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int,
                                   ctypes.POINTER(BpRenderOpts), ctypes.c_char_p]
    lib.bp_render_page.restype = ctypes.c_int
    lib.bp_list_form_fields.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.POINTER(BpFormField)),
                                        ctypes.POINTER(ctypes.c_int)]
    lib.bp_list_form_fields.restype = ctypes.c_int
    lib.bp_free_form_fields.argtypes = [ctypes.POINTER(BpFormField), ctypes.c_int]
    lib.bp_set_form_field.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p,
                                      ctypes.c_char_p, ctypes.c_size_t]
    lib.bp_set_form_field.restype = ctypes.c_int
    lib.bp_save_file.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]
    lib.bp_save_file.restype = ctypes.c_int
    lib.bp_verify_signatures.argtypes = [ctypes.c_void_p, ctypes.c_char_p,
                                         ctypes.POINTER(ctypes.POINTER(BpSigInfo)),
                                         ctypes.POINTER(ctypes.c_int)]
    lib.bp_verify_signatures.restype = ctypes.c_int
    lib.bp_free_signatures.argtypes = [ctypes.POINTER(BpSigInfo), ctypes.c_int]
    lib.bp_sign_file.argtypes = [ctypes.c_void_p, ctypes.POINTER(BpSignOpts), ctypes.c_char_p,
                                 ctypes.c_char_p, ctypes.c_size_t]
    lib.bp_sign_file.restype = ctypes.c_int
    lib.bp_create_digital_id.argtypes = [ctypes.POINTER(BpDigitalIdOpts), ctypes.c_char_p,
                                         ctypes.c_char_p, ctypes.c_size_t]
    lib.bp_create_digital_id.restype = ctypes.c_int
    return lib


def make_form_pdf(path):
    """Build a valid PDF 1.7 with Text, Checkbox, Choice, and ReadOnly fields."""
    stream = b"BT /F1 14 Tf 40 740 Td (BestPDF AcroForm Test) Tj ET"
    objs = [
        b"1 0 obj\n<< /Type /Catalog /Pages 2 0 R /AcroForm 10 0 R >>\nendobj\n",
        b"2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n",
        b"3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
        b"/Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R "
        b"/Annots [6 0 R 7 0 R 8 0 R 9 0 R] >>\nendobj\n",
        b"4 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>\nendobj\n",
        b"5 0 obj\n<< /Length " + str(len(stream)).encode() + b" >>\nstream\n" + stream + b"\nendstream\nendobj\n",
        b"6 0 obj\n<< /Type /Annot /Subtype /Widget /FT /Tx /T (FullName) /V (Initial) "
        b"/Rect [40 680 260 704] /P 3 0 R >>\nendobj\n",
        b"7 0 obj\n<< /Type /Annot /Subtype /Widget /FT /Btn /T (Agree) /V /Off /AS /Off "
        b"/Rect [40 640 58 658] /P 3 0 R >>\nendobj\n",
        b"8 0 obj\n<< /Type /Annot /Subtype /Widget /FT /Ch /Ff 131072 /T (Country) "
        b"/Opt [(Spain) (France) (Germany)] /V (Spain) /Rect [40 590 200 614] /P 3 0 R >>\nendobj\n",
        b"9 0 obj\n<< /Type /Annot /Subtype /Widget /FT /Tx /Ff 1 /T (Locked) /V (ReadOnlyVal) "
        b"/Rect [40 540 200 564] /P 3 0 R >>\nendobj\n",
        b"10 0 obj\n<< /Fields [6 0 R 7 0 R 8 0 R 9 0 R] >>\nendobj\n",
    ]
    out = bytearray(b"%PDF-1.7\n")
    offs = [0]
    for o in objs:
        offs.append(len(out))
        out.extend(o)
    xref = len(out)
    out.extend(f"xref\n0 {len(objs)+1}\n0000000000 65535 f \n".encode())
    for off in offs[1:]:
        out.extend(f"{off:010d} 00000 n \n".encode())
    out.extend(f"trailer\n<< /Size {len(objs)+1} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n".encode())
    with open(path, "wb") as f:
        f.write(out)


def make_test_certs(tmp):
    """Generate a CA cert + leaf signing cert + PKCS#12 bundle using openssl CLI."""
    ca_key = os.path.join(tmp, "ca.key")
    ca_crt = os.path.join(tmp, "ca.crt")
    leaf_key = os.path.join(tmp, "leaf.key")
    leaf_csr = os.path.join(tmp, "leaf.csr")
    leaf_crt = os.path.join(tmp, "leaf.crt")
    p12 = os.path.join(tmp, "leaf.p12")
    ext = os.path.join(tmp, "ext.cnf")
    with open(ext, "w") as f:
        f.write("basicConstraints=CA:FALSE\nkeyUsage=digitalSignature,nonRepudiation\n")

    subprocess.check_call([
        "openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
        "-keyout", ca_key, "-out", ca_crt, "-days", "365",
        "-subj", "/CN=BestPDF Test Root CA/O=BestPDF",
        "-addext", "basicConstraints=critical,CA:TRUE",
        "-addext", "keyUsage=critical,keyCertSign,cRLSign",
    ], stderr=subprocess.DEVNULL)
    subprocess.check_call([
        "openssl", "req", "-newkey", "rsa:2048", "-nodes",
        "-keyout", leaf_key, "-out", leaf_csr,
        "-subj", "/CN=Alice Engineer/emailAddress=alice@bestpdf.test",
    ], stderr=subprocess.DEVNULL)
    subprocess.check_call([
        "openssl", "x509", "-req", "-in", leaf_csr, "-CA", ca_crt, "-CAkey", ca_key,
        "-CAcreateserial", "-out", leaf_crt, "-days", "365", "-extfile", ext,
    ], stderr=subprocess.DEVNULL)
    subprocess.check_call([
        "openssl", "pkcs12", "-export", "-out", p12,
        "-inkey", leaf_key, "-in", leaf_crt, "-certfile", ca_crt,
        "-passout", "pass:p12secret",
    ], stderr=subprocess.DEVNULL)
    return ca_crt, leaf_crt, leaf_key, p12


def render_rgb(lib, doc, w=300, h=400):
    buf = ctypes.create_string_buffer(w * h * 4)
    opts = BpRenderOpts(num_threads=1, bg_rgba=0xFFFFFFFF)
    assert lib.bp_render_page(doc, 0, w, h, ctypes.byref(opts), buf) == 0
    return buf.raw


def main():
    lib = load_lib(SO_PATH)
    err = ctypes.create_string_buffer(256)
    passed = 0

    with tempfile.TemporaryDirectory() as tmp:
        form_pdf = os.path.join(tmp, "form.pdf")
        filled_pdf = os.path.join(tmp, "filled.pdf")
        signed_pem_pdf = os.path.join(tmp, "signed_pem.pdf")
        signed_p12_pdf = os.path.join(tmp, "signed_p12.pdf")
        double_signed_pdf = os.path.join(tmp, "double_signed.pdf")
        tampered_pdf = os.path.join(tmp, "tampered.pdf")

        make_form_pdf(form_pdf)
        ca_crt, leaf_crt, leaf_key, p12 = make_test_certs(tmp)

        # 1. List form fields
        doc = lib.bp_open_file(form_pdf.encode(), err, 256)
        assert doc, f"open form.pdf failed: {err.value}"
        img_before = render_rgb(lib, doc)

        fields = ctypes.POINTER(BpFormField)()
        cnt = ctypes.c_int(0)
        assert lib.bp_list_form_fields(doc, ctypes.byref(fields), ctypes.byref(cnt)) == 0
        assert cnt.value == 4, f"expected 4 fields, got {cnt.value}"
        fmap = {fields[i].name.decode(): (fields[i].type, fields[i].value.decode(), fields[i].option_count, fields[i].page_idx)
                for i in range(cnt.value)}
        assert fmap["FullName"] == (BP_FIELD_TEXT, "Initial", 0, 0)
        assert fmap["Agree"] == (BP_FIELD_CHECKBOX, "Off", 0, 0)
        assert fmap["Country"] == (BP_FIELD_CHOICE, "Spain", 3, 0)
        assert fmap["Locked"] == (BP_FIELD_TEXT, "ReadOnlyVal", 0, 0)
        lib.bp_free_form_fields(fields, cnt.value)
        passed += 1

        # 2. Reject read-only and missing fields
        assert lib.bp_set_form_field(doc, b"Locked", b"Hack", err, 256) == -1
        assert lib.bp_set_form_field(doc, b"DoesNotExist", b"X", err, 256) == -1
        passed += 1

        # 3. Edit text, checkbox, and choice fields + incremental save
        assert lib.bp_set_form_field(doc, b"FullName", b"Ada Lovelace", err, 256) == 0
        assert lib.bp_set_form_field(doc, b"Agree", b"true", err, 256) == 0
        assert lib.bp_set_form_field(doc, b"Country", b"Germany", err, 256) == 0
        assert lib.bp_save_file(doc, filled_pdf.encode(), err, 256) == 0, f"save failed: {err.value}"
        lib.bp_close(doc)
        passed += 1

        # 4. Reopen filled PDF: verify persisted values AND visual change (generated /AP streams)
        doc2 = lib.bp_open_file(filled_pdf.encode(), err, 256)
        assert doc2, f"reopen filled.pdf failed: {err.value}"
        img_after = render_rgb(lib, doc2)
        assert img_after != img_before, "Filled form rendered identically to unfilled form (/AP missing!)"

        fields2 = ctypes.POINTER(BpFormField)()
        cnt2 = ctypes.c_int(0)
        assert lib.bp_list_form_fields(doc2, ctypes.byref(fields2), ctypes.byref(cnt2)) == 0
        fmap2 = {fields2[i].name.decode(): fields2[i].value.decode() for i in range(cnt2.value)}
        assert fmap2["FullName"] == "Ada Lovelace"
        assert fmap2["Agree"] == "Yes"
        assert fmap2["Country"] == "Germany"
        lib.bp_free_form_fields(fields2, cnt2.value)
        passed += 1

        # 5. Sign filled PDF with PEM cert+key (visible signature box)
        sopts = BpSignOpts(
            field_name=b"ApprovalSig",
            reason=b"Approved for release",
            location=b"Madrid, ES",
            cert_pem_path=leaf_crt.encode(),
            key_pem_path=leaf_key.encode(),
            chain_pem_path=ca_crt.encode(),
            visible=1,
            page_idx=0,
            x0=0.55, y0=0.75, x1=0.92, y1=0.88,
        )
        assert lib.bp_sign_file(doc2, ctypes.byref(sopts), signed_pem_pdf.encode(), err, 256) == 0, f"sign PEM failed: {err.value}"
        lib.bp_close(doc2)
        passed += 1

        # 6. Verify PEM-signed PDF with BestPDF (with CA -> VALID, without CA -> VALID_UNTRUSTED)
        doc_s = lib.bp_open_file(signed_pem_pdf.encode(), err, 256)
        assert doc_s
        img_signed = render_rgb(lib, doc_s)
        assert img_signed != img_after, "Visible signature box did not render!"

        sigs = ctypes.POINTER(BpSigInfo)()
        scnt = ctypes.c_int(0)
        assert lib.bp_verify_signatures(doc_s, ca_crt.encode(), ctypes.byref(sigs), ctypes.byref(scnt)) == 0
        assert scnt.value == 1
        assert sigs[0].status == BP_SIG_VALID, f"expected VALID, got {sigs[0].status}: {sigs[0].detail}"
        assert sigs[0].covers_whole_doc == 1
        assert sigs[0].signer_name.decode() == "Alice Engineer"
        assert sigs[0].signer_email.decode() == "alice@bestpdf.test"
        assert sigs[0].issuer_name.decode() == "BestPDF Test Root CA"
        assert sigs[0].reason.decode() == "Approved for release"
        assert sigs[0].location.decode() == "Madrid, ES"
        lib.bp_free_signatures(sigs, scnt.value)

        sigs_u = ctypes.POINTER(BpSigInfo)()
        scnt_u = ctypes.c_int(0)
        assert lib.bp_verify_signatures(doc_s, None, ctypes.byref(sigs_u), ctypes.byref(scnt_u)) == 0
        assert scnt_u.value == 1 and sigs_u[0].status == BP_SIG_VALID_UNTRUSTED
        lib.bp_free_signatures(sigs_u, scnt_u.value)
        passed += 1

        # 7. Independent cross-check with Poppler pdfsig!
        out_pdfsig = subprocess.check_output(["pdfsig", "-nocert", signed_pem_pdf], stderr=subprocess.STDOUT).decode()
        assert "Signature is Valid." in out_pdfsig, f"Poppler pdfsig rejected our signature:\n{out_pdfsig}"
        assert "Alice Engineer" in out_pdfsig
        passed += 1

        # 8. Second counter-signature via PKCS#12 (.p12) on the already-signed PDF!
        # Both signatures must remain cryptographically valid (1st covers_whole_doc=0, 2nd covers_whole_doc=1).
        sopts2 = BpSignOpts(
            field_name=b"CounterSig",
            reason=b"Countersigned",
            p12_path=p12.encode(),
            key_password=b"p12secret",
            visible=0,
        )
        assert lib.bp_sign_file(doc_s, ctypes.byref(sopts2), double_signed_pdf.encode(), err, 256) == 0, f"sign P12 failed: {err.value}"
        lib.bp_close(doc_s)

        doc_d = lib.bp_open_file(double_signed_pdf.encode(), err, 256)
        assert doc_d
        sigs2 = ctypes.POINTER(BpSigInfo)()
        scnt2 = ctypes.c_int(0)
        assert lib.bp_verify_signatures(doc_d, ca_crt.encode(), ctypes.byref(sigs2), ctypes.byref(scnt2)) == 0
        assert scnt2.value == 2
        assert sigs2[0].status == BP_SIG_VALID and sigs2[0].covers_whole_doc == 0
        assert sigs2[1].status == BP_SIG_VALID and sigs2[1].covers_whole_doc == 1
        lib.bp_free_signatures(sigs2, scnt2.value)
        lib.bp_close(doc_d)

        out_pdfsig2 = subprocess.check_output(["pdfsig", "-nocert", double_signed_pdf], stderr=subprocess.STDOUT).decode()
        assert out_pdfsig2.count("Signature is Valid.") == 2, f"Poppler pdfsig failed on double-signed:\n{out_pdfsig2}"
        passed += 1

        # 9. Tamper detection: flip 1 byte inside signed content -> must report BP_SIG_INVALID_DIGEST
        raw = bytearray(open(signed_pem_pdf, "rb").read())
        idx = raw.index(b"Ada Lovelace")
        raw[idx] ^= 0x01
        open(tampered_pdf, "wb").write(raw)

        doc_t = lib.bp_open_file(tampered_pdf.encode(), err, 256)
        assert doc_t
        sigs_t = ctypes.POINTER(BpSigInfo)()
        scnt_t = ctypes.c_int(0)
        assert lib.bp_verify_signatures(doc_t, ca_crt.encode(), ctypes.byref(sigs_t), ctypes.byref(scnt_t)) == 0
        assert scnt_t.value == 1 and sigs_t[0].status == BP_SIG_INVALID_DIGEST, f"Tampered PDF not caught! status={sigs_t[0].status}"
        lib.bp_free_signatures(sigs_t, scnt_t.value)
        lib.bp_close(doc_t)
        passed += 1

        # 10. Create a brand-new Digital ID (.p12) directly with the engine, sign with it, and verify!
        own_p12 = os.path.join(tmp, "own_id.p12")
        own_signed = os.path.join(tmp, "own_signed.pdf")
        id_opts = BpDigitalIdOpts(
            common_name=b"Carlos Developer",
            email=b"carlos@kret.dev",
            organization=b"Kret Labs",
            org_unit=b"Engineering",
            country=b"ES",
            key_bits=2048,
            validity_days=365,
            password=b"my_p12_pass",
        )
        assert lib.bp_create_digital_id(ctypes.byref(id_opts), own_p12.encode(), err, 256) == 0, f"create_digital_id failed: {err.value}"
        doc_own = lib.bp_open_file(form_pdf.encode(), err, 256)
        assert doc_own
        sopts_own = BpSignOpts(
            field_name=b"OwnIdSig",
            reason=b"Self-issued Digital ID",
            p12_path=own_p12.encode(),
            key_password=b"my_p12_pass",
            visible=1, page_idx=0, x0=0.1, y0=0.7, x1=0.6, y1=0.85,
            show_email=1,
        )
        assert lib.bp_sign_file(doc_own, ctypes.byref(sopts_own), own_signed.encode(), err, 256) == 0, f"sign with own p12 failed: {err.value}"
        lib.bp_close(doc_own)

        doc_own_v = lib.bp_open_file(own_signed.encode(), err, 256)
        sigs_o = ctypes.POINTER(BpSigInfo)()
        scnt_o = ctypes.c_int(0)
        assert lib.bp_verify_signatures(doc_own_v, None, ctypes.byref(sigs_o), ctypes.byref(scnt_o)) == 0
        assert scnt_o.value == 1
        assert sigs_o[0].status == BP_SIG_VALID_UNTRUSTED
        assert sigs_o[0].cert_self_signed == 1
        assert sigs_o[0].signer_name.decode() == "Carlos Developer"
        assert sigs_o[0].signer_email.decode() == "carlos@kret.dev"
        lib.bp_free_signatures(sigs_o, scnt_o.value)
        lib.bp_close(doc_own_v)

        out_pdfsig_own = subprocess.check_output(["pdfsig", "-nocert", own_signed], stderr=subprocess.STDOUT).decode()
        assert "Signature is Valid." in out_pdfsig_own and "Carlos Developer" in out_pdfsig_own, out_pdfsig_own
        passed += 1

    print(f"PASS {SO_PATH}: {passed}/{passed} AcroForm + Signature + Poppler pdfsig checks passed")


if __name__ == "__main__":
    main()
