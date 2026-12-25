#!/usr/bin/env python3
"""Generated-PDF integration tests for optional content (OCG and OCMD).

Usage:
    python3 tests/ocg.py /path/to/libkret_pdf_engine.so [--fixtures DIR]
    KRET_PDF_LIB=/path/to/libkret_pdf_engine.so python3 tests/ocg.py

Every fixture is a one-page PDF written by this file and rendered through the
public C API on an opaque white background. Each page is either one solid
colour when the visibility decision is right, or a different solid colour when
it is wrong; the whole RGBA output is checked against the expected colour.

Covered:
  * marked content: /OC BDC with a name in /Properties or an inline
    dictionary, non-OC tags, BMC/EMC pairing, DP/MP, stray EMC, nested
    visible/hidden sequences, state not leaking out of a hidden sequence;
  * /OCProperties /D: /OFF, /ON, /BaseState (ON, OFF, Unchanged), absent
    /OCProperties, missing property names, fixed object-number identity;
  * OCMD: /P AllOn, AnyOn, AnyOff, AllOff and the AnyOn default, /VE with
    /And, /Or, /Not and nested expressions, /VE taking precedence over /P,
    OCGs inside an inline OCMD dictionary, arrays as property values;
  * XObjects: Form and Image XObjects with a hidden, visible or OCMD /OC,
    a hidden XObject never reached twice, marked content inside a form,
    forms calling forms, a dangling /OC reference failing open;
  * the streaming content reader (over 512 KiB, inline dict across refills)
    and the parallel chunk path (over 4 MiB, four threads);
  * the conformance fixture capa_oculta.pdf: layer 6 is /OFF, so the page
    must be the red background [220, 40, 40], not the blue layer.

Exit codes: 0 all checks passed, 1 one or more checks failed, 2 setup error.
"""
import argparse
import ctypes as C
import os
import sys
import zlib
from pathlib import Path

W = H = 40
TOL = 1
RED = (255, 0, 0, 255)
GREEN = (0, 255, 0, 255)
BLUE = (0, 0, 255, 255)
WHITE = (255, 255, 255, 255)
FIXTURE_RED = (220, 40, 40, 255)
A, B = 5, 6          # OCG object numbers used by most fixtures
OCMD = 7             # spare object number for a membership dictionary


def enc(s):
    return s.encode("latin1")


def fill(rgb):
    return "%.3f %.3f %.3f rg 0 0 %d %d re f\n" % (rgb[0] / 255.0, rgb[1] / 255.0, rgb[2] / 255.0, W, H)


def ocprops(off=(), on=(), base=None, d_extra=""):
    """Catalog /OCProperties with one default configuration /D."""
    ocgs = sorted(set(off) | set(on) | {A})
    d = ""
    if off:
        d += " /OFF [%s]" % " ".join("%d 0 R" % n for n in off)
    if on:
        d += " /ON [%s]" % " ".join("%d 0 R" % n for n in on)
    if base:
        d += " /BaseState /%s" % base
    d += d_extra
    return "/OCProperties << /OCGs [%s] /D <<%s >> >>" % (" ".join("%d 0 R" % n for n in ocgs), d)


def ocg(num=A, name="A"):
    return "<< /Type /OCG /Name (%s) >>" % name


def build(content, catalog_extra="", resources="", more_objs=None, compress=False,
          obj_bodies=None):
    """Assemble a one-page PDF: 1 catalog, 2 pages, 3 page, 4 content, then
    string object bodies from more_objs ({num: body_text}) or raw objects."""
    data = content.encode("latin1") if isinstance(content, str) else content
    dict_extra = ""
    if compress:
        data = zlib.compress(data)
        dict_extra = "/Filter /FlateDecode"
    objs = {
        1: enc("<< /Type /Catalog /Pages 2 0 R %s >>" % catalog_extra),
        2: enc("<< /Type /Pages /Kids [3 0 R] /Count 1 >>"),
        3: enc("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %d %d] /Resources << %s >> "
               "/Contents 4 0 R >>" % (W, H, resources)),
        4: (dict_extra, data),
    }
    for num, body in (more_objs or {}).items():
        if isinstance(body, tuple):
            objs[num] = body
        elif isinstance(body, bytes):
            objs[num] = body
        else:
            objs[num] = enc(body)
    for num, body in (obj_bodies or {}).items():
        objs[num] = body
    # OCG objects 5 and 6 exist in every fixture unless it defines its own.
    for num, nm in ((A, "A"), (B, "B")):
        if num not in objs:
            objs[num] = enc(ocg(num, nm))
    out = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
    offs = {}
    for num in sorted(objs):
        offs[num] = len(out)
        if isinstance(objs[num], tuple):
            d, payload = objs[num]
            out += b"%d 0 obj\n<< %s /Length %d >>\nstream\n" % (num, enc(d) if isinstance(d, str) else d, len(payload))
            out += payload + b"\nendstream\nendobj\n"
        else:
            out += b"%d 0 obj\n" % num + objs[num] + b"\nendobj\n"
    xref = len(out)
    n = max(objs) + 1
    out += b"xref\n0 %d\n0000000000 65535 f \n" % n
    for i in range(1, n):
        if i in offs:
            out += b"%010d 00000 n \n" % offs[i]
        else:
            out += b"0000000000 65535 f \n"
    out += b"trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (n, xref)
    return bytes(out)


def raw_obj(num, dict_str, payload):
    return (dict_str, payload)


def stream_obj(dict_entries, payload, compress=False):
    if compress:
        payload = zlib.compress(payload)
        dict_entries += " /Filter /FlateDecode"
    return (dict_entries.encode("latin1"), payload)


def form_xobj(resources="", oc=None, content=None):
    d = "/Type /XObject /Subtype /Form /BBox [0 0 %d %d] /Resources << %s >>" % (W, H, resources)
    if oc:
        d += " /OC " + oc
    return stream_obj(d, (content or fill(BLUE)).encode("latin1"))


def image_xobj(oc=None, rgb=(0, 0, 255)):
    d = ("/Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace /DeviceRGB "
         "/BitsPerComponent 8")
    if oc:
        d += " /OC " + oc
    return stream_obj(d, bytes(rgb) * 4)


# ----------------------------------------------------------------------------
# Case groups. Each case: (name, pdf_bytes, expected RGBA, threads).
# ----------------------------------------------------------------------------


def marked_content_cases():
    cases = []
    named = "/Properties << /L1 5 0 R /L2 6 0 R >>"
    off_b = ocprops(off=[B])
    on_ab = ocprops(on=[A, B])

    def add(name, content, expected, cat="", res=named, **kw):
        cases.append((name, build(content, catalog_extra=cat, resources=res, **kw), expected, 1))

    # Basic OCG visibility with the BDC /OC tag and a named property list.
    add("named_ocg_off_hidden", fill(RED) + "/OC /L1 BDC\n" + fill(BLUE) + "EMC\n", RED, ocprops(off=[A]))
    add("named_ocg_unlisted_visible", fill(RED) + "/OC /L1 BDC\n" + fill(BLUE) + "EMC\n", BLUE, ocprops())
    add("basestate_off_unlisted_hidden", fill(RED) + "/OC /L1 BDC\n" + fill(BLUE) + "EMC\n", RED,
        ocprops(base="OFF"))
    add("basestate_off_listed_on_visible", fill(RED) + "/OC /L1 BDC\n" + fill(BLUE) + "EMC\n", BLUE,
        ocprops(on=[A], base="OFF"))
    add("basestate_on_listed_off_hidden", fill(RED) + "/OC /L1 BDC\n" + fill(BLUE) + "EMC\n", RED,
        ocprops(off=[A], base="ON"))
    add("basestate_unchanged_listed_off_hidden", fill(RED) + "/OC /L1 BDC\n" + fill(BLUE) + "EMC\n", RED,
        ocprops(off=[A], base="Unchanged"))
    add("no_ocproperties_is_visible", fill(RED) + "/OC /L1 BDC\n" + fill(BLUE) + "EMC\n", BLUE, "")
    add("missing_property_name_fails_open", fill(RED) + "/OC /Nope BDC\n" + fill(BLUE) + "EMC\n", BLUE,
        ocprops(off=[A]), res="/Properties << /Other 5 0 R >>")
    add("no_properties_resource_fails_open", fill(RED) + "/OC /L1 BDC\n" + fill(BLUE) + "EMC\n", BLUE,
        ocprops(off=[A]), res="")
    add("second_ocg_independent", fill(RED) + "/OC /L2 BDC\n" + fill(BLUE) + "EMC\n", BLUE, ocprops(off=[A]))
    add("non_oc_tag_not_hidden", fill(RED) + "/Span /L1 BDC\n" + fill(BLUE) + "EMC\n", BLUE, ocprops(off=[A]))
    add("actualtext_tag_not_hidden", fill(RED) + "/Span << /ActualText (x) >> BDC\n" + fill(BLUE) + "EMC\n",
        BLUE, ocprops(off=[A]))
    add("dp_and_mp_not_hiding", fill(RED) + "/OC /L1 DP\n/Tag /L1 MP\n" + fill(BLUE), BLUE, ocprops(off=[A]))
    add("stray_emc_then_visible", fill(RED) + "EMC\n" + fill(BLUE), BLUE, ocprops(off=[A]))
    add("bdc_without_operands_visible", fill(RED) + "BDC\n" + fill(BLUE) + "EMC\n", BLUE, off_b)

    # Inline property dictionaries: direct OCG dict sees only /BaseState.
    add("inline_ocg_dict_visible", fill(RED) + "/OC << /Type /OCG /Name (L) >> BDC\n" + fill(BLUE) + "EMC\n",
        BLUE, ocprops())
    add("inline_ocg_dict_basestate_off_hidden",
        fill(RED) + "/OC << /Type /OCG /Name (L) >> BDC\n" + fill(BLUE) + "EMC\n", RED, ocprops(base="OFF"))
    add("inline_ocg_dict_string_escapes",
        fill(RED) + "/OC << /Type /OCG /Name (a\\(b\\)c) /Usage << /Print << /PrintState /OFF >> >> >> BDC\n"
        + fill(BLUE) + "EMC\n", BLUE, ocprops())
    add("inline_ocmd_dict_allon_one_off_hidden",
        fill(RED) + "/OC << /Type /OCMD /OCGs [5 0 R 6 0 R] /P /AllOn >> BDC\n" + fill(BLUE) + "EMC\n",
        RED, off_b)
    add("inline_ocmd_dict_anyon_one_on_visible",
        fill(RED) + "/OC << /Type /OCMD /OCGs [5 0 R 6 0 R] /P /AnyOn >> BDC\n" + fill(BLUE) + "EMC\n",
        BLUE, off_b)
    add("inline_ocmd_dict_alloff_both_off_visible",
        fill(RED) + "/OC << /Type /OCMD /OCGs [5 0 R 6 0 R] /P /AllOff >> BDC\n" + fill(BLUE) + "EMC\n",
        BLUE, ocprops(off=[A, B]))

    # Content after EMC and state isolation of a hidden sequence.
    add("visible_after_hidden_emc", fill(RED) + "/OC /L1 BDC\n" + fill(BLUE) + "EMC\n" + fill(GREEN),
        GREEN, ocprops(off=[A]))
    add("hidden_colour_does_not_leak",
        fill(RED) + "/OC /L1 BDC\n0 1 0 rg 0 0 %d %d re f\n" % (W, H)
        + "EMC\n0 0 %d %d re f\n" % (W, H), RED, ocprops(off=[A]))
    add("hidden_qQ_does_not_leak",
        fill(RED) + "/OC /L1 BDC\nq 0 0 1 rg 0 0 %d %d re f Q\n" % (W, H) + "EMC\n" + fill(GREEN),
        GREEN, ocprops(off=[A]))

    # Nested marked content.
    add("bmc_nested_in_hidden",
        fill(RED) + "/OC /L1 BDC\n" + fill(BLUE) + "/Tag BMC\n" + fill(BLUE) + "EMC\n" + fill(BLUE)
        + "EMC\n" + fill(GREEN), GREEN, ocprops(off=[A]))
    add("hidden_bdc_inside_bmc",
        fill(RED) + "/P BMC\n/OC /L1 BDC\n" + fill(BLUE) + "EMC\n" + fill(GREEN) + "EMC\n",
        GREEN, ocprops(off=[A]))
    add("visible_layer_inside_visible_layer",
        fill(RED) + "/OC /L1 BDC\n" + fill(RED) + "/OC /L2 BDC\n" + fill(BLUE) + "EMC\n" + fill(GREEN)
        + "EMC\n", GREEN, on_ab)
    add("hidden_layer_inside_visible_layer",
        fill(RED) + "/OC /L1 BDC\n" + fill(BLUE) + "/OC /L2 BDC\n" + fill(RED) + "EMC\n" + "EMC\n",
        BLUE, off_b)
    add("visible_layer_inside_hidden_layer",
        fill(RED) + "/OC /L2 BDC\n" + fill(BLUE) + "/OC /L1 BDC\n" + fill(GREEN) + "EMC\n" + fill(BLUE)
        + "EMC\n", RED, off_b)
    # Inline image data inside a hidden layer may spell operator names; it
    # must be consumed as image data, not parsed as EMC / BDC tokens.
    add("inline_image_inside_hidden_layer",
        fill(RED) + "/OC /L1 BDC\nBI /W 4 /H 1 /CS /RGB /BPC 8 ID EMC EMC EMC\x00x EI\nEMC\n" + fill(GREEN),
        GREEN, ocprops(off=[A]))
    add("two_hidden_layers_sequential",
        fill(RED) + "/OC /L2 BDC\n" + fill(BLUE) + "EMC\n/OC /L2 BDC\n" + fill(BLUE) + "EMC\n" + fill(GREEN),
        GREEN, off_b)
    add("nested_inline_dict_inside_hidden",
        fill(RED) + "/OC /L2 BDC\n" + fill(BLUE) + "/OC << /Type /OCG >> BDC\n" + fill(BLUE)
        + "EMC\nEMC\n" + fill(GREEN), GREEN, off_b)
    return cases


def ocmd_policy_cases():
    cases = []

    def add(name, ocmd_body, expected, off=(B,), on=(), extra=None):
        res = "/Properties << /L 7 0 R >>"
        more = {A: ocg(A, "A"), B: ocg(B, "B"), OCMD: ocmd_body}
        more.update(extra or {})
        content = fill(RED) + "/OC /L BDC\n" + fill(BLUE) + "EMC\n"
        cases.append((name, build(content, catalog_extra=ocprops(off=off, on=on), resources=res,
                                  more_objs=more), expected, 1))

    ab = "<< /Type /OCMD /OCGs [5 0 R 6 0 R] /P /%s >>"
    # A is on, B is off.
    add("ocmd_allon_one_off_hidden", ab % "AllOn", RED)
    add("ocmd_anyon_one_on_visible", ab % "AnyOn", BLUE)
    add("ocmd_anyoff_one_off_visible", ab % "AnyOff", BLUE)
    add("ocmd_alloff_one_on_hidden", ab % "AllOff", RED)
    # Both off.
    add("ocmd_alloff_both_off_visible", ab % "AllOff", BLUE, off=(A, B))
    add("ocmd_anyoff_both_off_visible", ab % "AnyOff", BLUE, off=(A, B))
    add("ocmd_anyon_both_off_hidden", ab % "AnyOn", RED, off=(A, B))
    add("ocmd_allon_both_off_hidden", ab % "AllOn", RED, off=(A, B))
    # Both on.
    add("ocmd_allon_both_on_visible", ab % "AllOn", BLUE, off=(), on=(A, B))
    add("ocmd_alloff_both_on_hidden", ab % "AllOff", RED, off=(), on=(A, B))
    # Default policy is AnyOn.
    add("ocmd_default_policy_anyon_one_on", "<< /Type /OCMD /OCGs [5 0 R 6 0 R] >>", BLUE)
    add("ocmd_default_policy_anyon_both_off", "<< /Type /OCMD /OCGs [5 0 R 6 0 R] >>", RED, off=(A, B))
    # Single member and empty member list.
    add("ocmd_single_member_off_hidden", "<< /Type /OCMD /OCGs [6 0 R] /P /AnyOn >>", RED)
    add("ocmd_single_member_on_visible", "<< /Type /OCMD /OCGs [5 0 R] /P /AnyOn >>", BLUE)
    add("ocmd_empty_members_visible", "<< /Type /OCMD /OCGs [] /P /AllOn >>", BLUE)
    # Visibility expressions.
    add("ocmd_ve_and_one_off_hidden", "<< /Type /OCMD /VE [/And 5 0 R 6 0 R] >>", RED)
    add("ocmd_ve_and_both_on_visible", "<< /Type /OCMD /VE [/And 5 0 R 6 0 R] >>", BLUE, off=(), on=(A, B))
    add("ocmd_ve_or_one_on_visible", "<< /Type /OCMD /VE [/Or 5 0 R 6 0 R] >>", BLUE)
    add("ocmd_ve_or_both_off_hidden", "<< /Type /OCMD /VE [/Or 5 0 R 6 0 R] >>", RED, off=(A, B))
    add("ocmd_ve_not_off_member_visible", "<< /Type /OCMD /VE [/Not 6 0 R] >>", BLUE)
    add("ocmd_ve_not_on_member_hidden", "<< /Type /OCMD /VE [/Not 5 0 R] >>", RED)
    add("ocmd_ve_nested_true", "<< /Type /OCMD /VE [/And 5 0 R [/Or 6 0 R 5 0 R]] >>", BLUE)
    add("ocmd_ve_nested_false", "<< /Type /OCMD /VE [/And 6 0 R [/Or 6 0 R 5 0 R]] >>", RED)
    add("ocmd_ve_deep_nesting", "<< /Type /OCMD /VE [/Not [/Not [/And 5 0 R [/Not 6 0 R]]]] >>", BLUE)
    add("ocmd_ve_precedence_over_p",
        "<< /Type /OCMD /OCGs [5 0 R] /P /AllOn /VE [/Not 5 0 R] >>", RED)
    add("ocmd_ve_ref_to_array",
        "<< /Type /OCMD /VE 8 0 R >>", RED, off=(B,),
        extra={8: "<< /Length 0 >>".replace("<< /Length 0 >>", "[ /And 5 0 R 6 0 R ]")})
    return cases


def xobject_cases():
    cases = []
    fm = "/XObject << /Fm 7 0 R >>"

    def add(name, content, expected, cat, res, more, **kw):
        cases.append((name, build(content, catalog_extra=cat, resources=res, more_objs=more, **kw),
                      expected, 1))

    off_b = ocprops(off=[B])
    off_a = ocprops(off=[A])
    on_all = ocprops()

    # Form XObject with its own /OC entry.
    add("form_oc_hidden_not_drawn", fill(RED) + "/Fm Do\n", RED, off_a, fm,
        {A: ocg(), 7: form_xobj(oc="5 0 R")})
    add("form_oc_visible_drawn", fill(RED) + "/Fm Do\n", BLUE, on_all, fm,
        {A: ocg(), 7: form_xobj(oc="5 0 R")})
    add("form_oc_ocmd_hidden_not_drawn", fill(RED) + "/Fm Do\n", RED, off_b, fm,
        {A: ocg(A), B: ocg(B), 7: form_xobj(oc="8 0 R"),
         8: "<< /Type /OCMD /OCGs [5 0 R 6 0 R] /P /AllOn >>"})
    add("form_oc_ocmd_visible_drawn", fill(RED) + "/Fm Do\n", BLUE, off_b, fm,
        {A: ocg(A), B: ocg(B), 7: form_xobj(oc="8 0 R"),
         8: "<< /Type /OCMD /OCGs [5 0 R 6 0 R] /P /AnyOn >>"})
    add("form_oc_dangling_ref_fails_open", fill(RED) + "/Fm Do\n", BLUE, off_a, fm,
        {7: form_xobj(oc="99 0 R")})
    add("form_oc_inline_dict_hidden", fill(RED) + "/Fm Do\n", RED, off_a, fm,
        {7: form_xobj(oc="<< /Type /OCMD /OCGs [5 0 R] /P /AnyOn >>")})

    # Marked content inside a form resolves against the catalog configuration.
    add("form_inner_hidden_bdc", fill(BLUE) + "/Fm Do\n", RED, off_a,
        "/Properties << /L1 5 0 R >> " + fm,
        {A: ocg(), 7: form_xobj("/Properties << /L1 5 0 R >>",
                                content=fill(RED) + "/OC /L1 BDC\n" + fill(BLUE) + "EMC\n")})
    add("form_inner_ocmd_inline_dict", fill(BLUE) + "/Fm Do\n", GREEN, off_b,
        "/XObject << /Fm 7 0 R >>",
        {A: ocg(A), B: ocg(B),
         7: form_xobj("", content=fill(GREEN)
                      + "/OC << /Type /OCMD /OCGs [5 0 R 6 0 R] /P /AllOff >> BDC\n"
                      + fill(BLUE) + "EMC\n")})
    add("form_inner_visible_after_hidden",
        "/Fm Do\n", GREEN, off_a, fm,
        {A: ocg(), 7: form_xobj("/Properties << /L1 5 0 R >>",
                                content=fill(RED) + "/OC /L1 BDC\n" + fill(BLUE) + "EMC\n"
                                + fill(GREEN))})

    # Forms calling forms.
    both = "/XObject << /FA 7 0 R >>"
    add("nested_form_inner_oc_hidden", fill(RED) + "/FA Do\n", GREEN, off_b, both,
        {A: ocg(), B: ocg(B), 7: form_xobj("", oc="5 0 R",
                                           content=fill(GREEN) + "/FB Do\n"),
         8: form_xobj("/XObject << /FB 8 0 R >>", oc="6 0 R")})
    add("nested_form_outer_oc_hidden", fill(RED) + "/FA Do\n", RED, off_a, both,
                # FA (OCG 5) is OFF here; FB (OCG 6) is on but never reached.
        {A: ocg(), B: ocg(B), 7: form_xobj("", oc="5 0 R",
                                           content=fill(GREEN) + "/FB Do\n"),
         8: form_xobj("/XObject << /FB 8 0 R >>", oc="6 0 R")})
    add("nested_form_inner_hidden_layer", fill(RED) + "/FA Do\n", BLUE, off_b, both,
        {A: ocg(A), B: ocg(B), 7: form_xobj("/Properties << /L2 6 0 R >>", oc="5 0 R",
                                            content=fill(BLUE) + "/OC /L2 BDC\n" + fill(RED) + "EMC\n")})

    # Image XObjects with /OC.
    im = "/XObject << /Im 7 0 R >>"
    draw_im = "q %d 0 0 %d 0 0 cm /Im Do Q\n" % (W, H)
    add("image_oc_hidden_not_drawn", fill(RED) + draw_im, RED, off_a, im,
        {A: ocg(), 7: image_xobj(oc="5 0 R")})
    add("image_oc_visible_drawn", fill(RED) + draw_im, BLUE, on_all, im,
        {A: ocg(), 7: image_xobj(oc="5 0 R")})
    add("image_oc_ocmd_hidden_not_drawn", fill(RED) + draw_im, RED, off_b, im,
        {A: ocg(A), B: ocg(B), 7: image_xobj(oc="8 0 R"),
         8: "<< /Type /OCMD /OCGs [5 0 R 6 0 R] /P /AllOn >>"})
    add("image_oc_missing_name_fails_open", fill(RED) + "/Im Do\n", RED, off_a, im,
        {7: image_xobj(oc="5 0 R")})
    return cases


def streaming_cases():
    cases = []
    named = "/Properties << /L1 5 0 R /L2 6 0 R >>"
    off_b = ocprops(off=[B])

    # More than 512 KiB of content selects the streaming content reader; the
    # inline OCMD dictionary must survive buffer refills wherever it lands.
    for pad in (65000, 65500, 66000, 131000, 600000):
        content = (fill(RED)
                   + "/OC << /Type /OCMD /OCGs [5 0 R 6 0 R] /P /AllOn >> BDC\n" + fill(BLUE) + "EMC\n"
                   + "%" + "p" * pad + "\n" + fill(GREEN))
        cases.append(("reader_inline_dict_pad_%d" % pad,
                      build(content, catalog_extra=off_b, resources=named,
                            more_objs={A: ocg(A), B: ocg(B)}), GREEN, 1))
    # A hidden named layer late in a big stream, then a visible one.
    content = (fill(RED) + "%" + "q" * 600000 + "\n/OC /L2 BDC\n" + fill(BLUE) + "EMC\n"
               + "/OC /L1 BDC\n" + fill(GREEN) + "EMC\n")
    cases.append(("reader_named_layers_after_pad",
                  build(content, catalog_extra=off_b, resources=named,
                        more_objs={A: ocg(A), B: ocg(B)}), GREEN, 1))

    # More than 4 MiB of content with four threads selects the parallel chunk
    # path: hidden layers (named, with a nested BMC and an inline OCMD dict)
    # and a hidden form must be skipped, leaving the visible green form.
    res = "/XObject << /FmV 7 0 R /FmH 8 0 R >> " + named
    big_content = ("/FmV Do\n"
                   "/OC /L2 BDC\n" + fill(BLUE)
                   + "/Tag BMC\n" + fill(BLUE) + "EMC\n"
                   + "/OC << /Type /OCMD /OCGs [5 0 R 6 0 R] /P /AllOn >> BDC\n" + fill(BLUE) + "EMC\n"
                   + "EMC\n"
                   + "/FmH Do\n"
                   + "%" + "z" * 4400000 + "\n")
    big = build(big_content, catalog_extra=off_b, resources=res,
                more_objs={A: ocg(A), B: ocg(B),
                           7: form_xobj(content=fill(GREEN)),
                           8: form_xobj(oc="6 0 R", content=fill(BLUE))},
                compress=True)
    cases.append(("parallel_hidden_layers_and_form", big, GREEN, 4))

    # Same shape without hidden content: the parallel path still paints a
    # visible named layer.
    vis_content = ("/FmV Do\n/OC /L1 BDC\n" + fill(RED) + "EMC\n/OC /L1 BDC\n" + fill(GREEN) + "EMC\n"
                   + "%" + "z" * 4400000 + "\n")
    vis = build(vis_content, catalog_extra=off_b, resources=res,
                more_objs={A: ocg(A), B: ocg(B),
                           7: form_xobj(content=fill(BLUE)),
                           8: form_xobj(oc="6 0 R", content=fill(BLUE))}, compress=True)
    cases.append(("parallel_visible_layer", vis, GREEN, 4))
    return cases


# ----------------------------------------------------------------------------
# Public C API wrapper
# ----------------------------------------------------------------------------


class RenderOpts(C.Structure):
    _fields_ = [("num_threads", C.c_int), ("use_viewport", C.c_int),
                ("vx0", C.c_double), ("vy0", C.c_double),
                ("vx1", C.c_double), ("vy1", C.c_double),
                ("bg_rgba", C.c_uint32), ("font_dir", C.c_char_p)]


class Engine:
    def __init__(self, path):
        self.lib = C.CDLL(os.path.abspath(path))
        lib = self.lib
        lib.bp_open_memory.argtypes = [C.c_char_p, C.c_size_t, C.c_char_p, C.c_size_t]
        lib.bp_open_memory.restype = C.c_void_p
        lib.bp_close.argtypes, lib.bp_close.restype = [C.c_void_p], None
        lib.bp_page_count.argtypes, lib.bp_page_count.restype = [C.c_void_p], C.c_int
        lib.bp_render_page.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int,
                                       C.POINTER(RenderOpts), C.POINTER(C.c_uint8)]
        lib.bp_render_page.restype = C.c_int

    def render_memory(self, pdf_bytes, w, h, num_threads=1):
        err = C.create_string_buffer(1024)
        doc = self.lib.bp_open_memory(pdf_bytes, len(pdf_bytes), err, len(err))
        if not doc:
            raise AssertionError("bp_open_memory failed: %s"
                                 % err.value.decode("utf-8", "replace").strip())
        try:
            pages = int(self.lib.bp_page_count(doc))
            if pages != 1:
                raise AssertionError("bp_page_count returned %d for a one-page fixture" % pages)
            opts = RenderOpts()
            opts.num_threads = int(num_threads)
            opts.bg_rgba = 0xFFFFFFFF
            buf = (C.c_uint8 * (w * h * 4))()
            rc = int(self.lib.bp_render_page(doc, 0, w, h, C.byref(opts), buf))
            if rc != 0:
                raise AssertionError("bp_render_page(%dx%d, threads=%d) returned %d"
                                     % (w, h, num_threads, rc))
            return bytes(buf)
        finally:
            self.lib.bp_close(doc)


def check_solid(raw, w, h, expected, tol=TOL):
    """Return (bad_count, first mismatch description)."""
    bad = 0
    first = None
    for i in range(w * h):
        o = i * 4
        got = (raw[o], raw[o + 1], raw[o + 2], raw[o + 3])
        if any(abs(got[c] - expected[c]) > tol for c in range(4)):
            bad += 1
            if first is None:
                first = "(%d,%d) got %s expected %s" % (i % w, i // w, got, expected)
    return bad, first


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("library", nargs="?", help="libkret_pdf_engine shared library")
    ap.add_argument("--fixtures", default=None,
                    help="directory holding capa_oculta.pdf (default: "
                         ".tmp/conformidad/evidence/fixtures next to tests/)")
    args = ap.parse_args(argv)
    lib_path = args.library or os.environ.get("KRET_PDF_LIB")
    if not lib_path or not os.path.exists(lib_path):
        print("error: library not found: %r" % (lib_path,), file=sys.stderr)
        return 2
    eng = Engine(lib_path)
    cases = marked_content_cases() + ocmd_policy_cases() + xobject_cases() + streaming_cases()
    names = [c[0] for c in cases]
    if len(set(names)) != len(names):
        print("error: duplicate case names", file=sys.stderr)
        return 2
    passed = failed = 0
    for name, pdf, expected, threads in cases:
        try:
            raw = eng.render_memory(pdf, W, H, threads)
            bad, first = check_solid(raw, W, H, expected)
            if bad:
                failed += 1
                print("FAIL %-44s %d/%d pixels wrong, first %s" % (name, bad, W * H, first))
            else:
                passed += 1
                print("ok   %-44s threads=%d" % (name, threads))
        except Exception as e:
            failed += 1
            print("FAIL %-44s %s" % (name, e))

    # Conformance fixture capa_oculta.pdf: red background, blue OCG 6 in /OFF.
    fixdir = Path(args.fixtures) if args.fixtures else Path(__file__).resolve().parent.parent / ".tmp" / "conformidad" / "evidence" / "fixtures"
    fx = fixdir / "capa_oculta.pdf"
    if fx.exists():
        try:
            raw = eng.render_memory(fx.read_bytes(), 200, 200, 1)
            bad, first = check_solid(raw, 200, 200, FIXTURE_RED)
            if bad:
                failed += 1
                print("FAIL %-44s %d/40000 pixels wrong, first %s" % ("capa_oculta_fixture", bad, first))
            else:
                passed += 1
                print("ok   %-44s 200x200 [220, 40, 40]" % "capa_oculta_fixture")
        except Exception as e:
            failed += 1
            print("FAIL %-44s %s" % ("capa_oculta_fixture", e))
    else:
        print("skip capa_oculta_fixture (not found: %s)" % fx)

    print("%d passed, %d failed" % (passed, failed))
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
