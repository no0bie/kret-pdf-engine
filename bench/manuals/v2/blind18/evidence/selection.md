# blind18 selection record

Generated from the frozen files before the first scoring run (see `freeze.json`). Everything below is a record of what the fixed rules produced; no engine output was consulted while selecting.

## Provenance

- Baseline engine: clean `git archive c4a1efa` (`c4a1efae92a10d146dbd87008ca96b1f16ecbc1d`), extracted outside the working tree, `make -j8` rc=0, `build/libkret_pdf_engine.so`.
- Render: Poppler `pdftoppm` 26.12.0 (300 dpi pages, 450 dpi table crops), `pdftotext -bbox` 26.12.0 word boxes as a locating second witness.
- OCR second witness: Tesseract 5.5.3 (`--psm 4`/`6`, TSV with word boxes) over the 450 dpi crops; outputs under `evidence/ocr/`. The crop images themselves were opened and read directly for every transcription (PIL 12.2.0 crop of the 450 dpi page render). The PNG crops and full-page renders stay in the blind18 session scratch directory (`evidence/render/`, `render450/`) and are not part of this diff to keep it text-only; they regenerate with the commands recorded in each case's `evidence.render`.
- Python 3.14.10, gcc 16.2.1 (GCC), Linux x86_64. Corpus: `bench/manuals/corpus` (v2 effective manifest pins).

## Candidate pool

- v2 corpus: 100 documents. Excluded because they appear in the original 49-cell suite or hold15 (11): `nxp_pca9685_datasheet.pdf`, `nxp_pcf8574_datasheet.pdf`, `onsemi_ncp1117_datasheet.pdf`, `stmicroelectronics_lis3dh_datasheet.pdf`, `stmicroelectronics_stm32f103c8_datasheet.pdf`, `texas-instruments_ads1115_datasheet.pdf`, `texas-instruments_drv8825_datasheet.pdf`, `texas-instruments_ina219_datasheet.pdf`, `texas-instruments_ne555_datasheet.pdf`, `fluke-87v-max-users-manual.pdf`, `tektronix-tbs1000b-user-manual.pdf`.
- Remaining unused v2 documents: 89; unencrypted: 72; unencrypted in electronics/equipment: 42.
- Order: SHA-256 of the relative path (unbiased by content), ascending. `evidence/candidate-scan.json` holds `[order, doc, pages with >=3 header-label words and a value+unit pair]` for all 42.

| order | doc | pages | bytes | first qualifying page |
|---|---|---:|---:|---:|
| 1 | `equipment/siglent-sds2000x-plus-user-manual.pdf` | 260 | 15308208 | none |
| 2 | `equipment/xerox-versalink-c405-user-guide.pdf` | 274 | 2203924 | none |
| 3 | `electronics/espressif_esp32-c3_series_datasheet.pdf` | 78 | 902304 | 55 |
| 4 | `electronics/stmicroelectronics_vl53l0x_datasheet.pdf` | 38 | 2234827 | 17 |
| 5 | `electronics/analog-devices_ad7190_datasheet.pdf` | 40 | 661794 | none |
| 6 | `electronics/texas-instruments_lm358_datasheet.pdf` | 68 | 4150024 | 4 |
| 7 | `electronics/stmicroelectronics_rm0008_reference_manual.pdf` | 1136 | 13119424 | none |
| 8 | `electronics/analog-devices_max30102_datasheet.pdf` | 32 | 917300 | 2 |
| 9 | `electronics/espressif_esp32-s3_series_datasheet.pdf` | 87 | 1098115 | 64 |
| 10 | `electronics/texas-instruments_msp430g2553_datasheet.pdf` | 87 | 2003760 | 21 |
| 11 | `equipment/zebra-zt411-zt421-user-guide.pdf` | 235 | 46748934 | none |
| 12 | `equipment/dymo-labelwriter-550-series-user-guide.pdf` | 21 | 501816 | none |
| 13 | `electronics/stmicroelectronics_stm32h743vi_datasheet.pdf` | 357 | 7075281 | 103 |
| 14 | `electronics/stmicroelectronics_stm32g071rb_datasheet.pdf` | 143 | 3287914 | 55 |
| 15 | `electronics/raspberry-pi_rp2040_datasheet.pdf` | 615 | 6780766 | 158 |
| 16 | `electronics/texas-instruments_sn65hvd230_datasheet.pdf` | 43 | 812033 | 5 |
| 17 | `electronics/analog-devices_ad8226_datasheet.pdf` | 28 | 1573227 | 3 |
| 18 | `electronics/espressif_esp32_series_datasheet.pdf` | 78 | 989523 | 43 |
| 19 | `electronics/stmicroelectronics_stm32f407vg_datasheet.pdf` | 206 | 2792056 | 80 |
| 20 | `equipment/gwinstek-gds-1000u-series-user-manual.pdf` | 131 | 2759092 | none |
| 21 | `electronics/onsemi_lm317_datasheet.pdf` | 14 | 429366 | 2 |
| 22 | `equipment/hp-laserjet-pro-m304-m305-m404-m405-user-guide.pdf` | 140 | 2276589 | none |
| 23 | `equipment/fluke-87v-ex-users-manual.pdf` | 64 | 1074040 | 42 |
| 24 | `equipment/rohde-schwarz-nge100-power-supply-user-manual.pdf` | 114 | 5023588 | none |
| 25 | `electronics/espressif_esp32_technical_reference_manual.pdf` | 791 | 10193172 | 474 |
| 26 | `equipment/hikvision-network-camera-user-manual.pdf` | 128 | 2469912 | none |
| 27 | `equipment/anritsu-site-master-s3xxe-user-guide.pdf` | 128 | 12336891 | none |
| 28 | `equipment/flir-edge-series-user-manual.pdf` | 16 | 1009108 | none |
| 29 | `equipment/weg-cfw300-frequency-inverter-user-manual.pdf` | 153 | 12736376 | none |
| 30 | `electronics/texas-instruments_msp430x2xx_family_users_guide.pdf` | 703 | 9952227 | none |
| 31 | `electronics/analog-devices_adxl362_datasheet.pdf` | 47 | 1728067 | 4 |
| 32 | `equipment/schneider-altivar-machine-atv320-programming-manual.pdf` | 460 | 7165399 | none |
| 33 | `electronics/texas-instruments_ads1299_datasheet.pdf` | 84 | 1842419 | 7 |
| 34 | `equipment/epson-et-2850-users-guide.pdf` | 259 | 2562797 | none |
| 35 | `equipment/axis-p13-series-network-camera-user-manual.pdf` | 24 | 705942 | none |
| 36 | `equipment/yaskawa-v1000-technical-manual.pdf` | 512 | 10135941 | none |
| 37 | `equipment/siemens-simatic-s7-1200-system-manual.pdf` | 1374 | 35605064 | 92 |
| 38 | `equipment/abb-acs580-standard-control-program-firmware-manual.pdf` | 492 | 8967078 | none |
| 39 | `equipment/fluke-83-85-87-service-manual.pdf` | 99 | 6429464 | none |
| 40 | `electronics/analog-devices_ad8232_datasheet.pdf` | 32 | 685826 | 4 |
| 41 | `electronics/analog-devices_adxl345_datasheet.pdf` | 36 | 1487158 | 3 |
| 42 | `equipment/tektronix-tbs1000b-service-manual.pdf` | 33 | 1554718 | none |

## Selection outcome (fixed document order, first qualifying page each)

| doc | page | cases | page render sha256 | v2 pin sha256 |
|---|---:|---:|---|---|
| `electronics/espressif_esp32-c3_series_datasheet.pdf` | 55 | 7 | `fede706c39ce663c861136724ffe32dff3f1407fa7f2dac18bbd0d21f0634205` | `fede706c39ce663c861136724ffe32dff3f1407fa7f2dac18bbd0d21f0634205` |
| `electronics/stmicroelectronics_vl53l0x_datasheet.pdf` | 17 | 5 | `f0ae51414474d311bc24c60cd77bfff968ea5c2b3765b2fb2a390b3078dd49be` | `f0ae51414474d311bc24c60cd77bfff968ea5c2b3765b2fb2a390b3078dd49be` |
| `electronics/texas-instruments_lm358_datasheet.pdf` | 4 | 2 | `6f3118606d0a0da321221384c1882bf01979fd3da40045f760728b65cdfa842a` | `6f3118606d0a0da321221384c1882bf01979fd3da40045f760728b65cdfa842a` |
| `electronics/analog-devices_max30102_datasheet.pdf` | 2 | 8 | `252e039335aea4bf1dae577eada92fe2630bce123fde691a11b3d890bfd0b53c` | `252e039335aea4bf1dae577eada92fe2630bce123fde691a11b3d890bfd0b53c` |
| `electronics/espressif_esp32-s3_series_datasheet.pdf` | 64 | 8 | `2d5a7cb7fd559d8d972bd88db32669c0196d23f22d7afaafb0f63d099b589a3f` | `2d5a7cb7fd559d8d972bd88db32669c0196d23f22d7afaafb0f63d099b589a3f` |

Cells per document: {"electronics/espressif_esp32-c3_series_datasheet.pdf": 7, "electronics/stmicroelectronics_vl53l0x_datasheet.pdf": 5, "electronics/texas-instruments_lm358_datasheet.pdf": 2, "electronics/analog-devices_max30102_datasheet.pdf": 8, "electronics/espressif_esp32-s3_series_datasheet.pdf": 8}. Cumulative in document order: 7, 12, 14, 22, 30, so the stopping rule (first reach >= 30) ends the cohort at 30 cells from five documents / five pages. The 12-per-document cap was never reached (largest document contributes 8).

## Cells excluded by the cell-level rule (a row with >=2 numeric cells that has no real wrong-row partner)

| doc | page | row | column | printed | why |
|---|---:|---|---|---|---|
| `espressif_esp32-c3_series_datasheet.pdf` | 55 | VDDA, VDD3P3, VDD3P3_RTC | Typ | 3.3 V | same column prints only identical quantities in every other row |
| `espressif_esp32-c3_series_datasheet.pdf` | 55 | VDDA, VDD3P3, VDD3P3_RTC | Max | 3.6 V | same column prints only identical quantities in every other row |
| `espressif_esp32-c3_series_datasheet.pdf` | 55 | VDD3P3_CPU | Typ | 3.3 V | same column prints only identical quantities in every other row |
| `espressif_esp32-c3_series_datasheet.pdf` | 55 | VDD3P3_CPU | Max | 3.6 V | same column prints only identical quantities in every other row |
| `espressif_esp32-c3_series_datasheet.pdf` | 55 | VDD_SPI (as input) | Typ | 3.3 V | same column prints only identical quantities in every other row |
| `espressif_esp32-c3_series_datasheet.pdf` | 55 | VDD_SPI (as input) | Max | 3.6 V | same column prints only identical quantities in every other row |
| `stmicroelectronics_vl53l0x_datasheet.pdf` | 17 | CL | Typical | 125 pF | same column prints only identical quantities in every other row |
| `espressif_esp32-s3_series_datasheet.pdf` | 64 | VDDA, VDD3P3 | Typ | 3.3 V | same column prints only identical quantities in every other row |
| `espressif_esp32-s3_series_datasheet.pdf` | 64 | VDDA, VDD3P3 | Max | 3.6 V | same column prints only identical quantities in every other row |
| `espressif_esp32-s3_series_datasheet.pdf` | 64 | VDD3P3_RTC | Typ | 3.3 V | same column prints only identical quantities in every other row |
| `espressif_esp32-s3_series_datasheet.pdf` | 64 | VDD3P3_RTC | Max | 3.6 V | same column prints only identical quantities in every other row |
| `espressif_esp32-s3_series_datasheet.pdf` | 64 | VDD_SPI (as input) | Typ | 3.3 V | same column prints only identical quantities in every other row |
| `espressif_esp32-s3_series_datasheet.pdf` | 64 | VDD_SPI (as input) | Max | 3.6 V | same column prints only identical quantities in every other row |
| `espressif_esp32-s3_series_datasheet.pdf` | 64 | VDD3P3_CPU | Typ | 3.3 V | same column prints only identical quantities in every other row |
| `espressif_esp32-s3_series_datasheet.pdf` | 64 | VDD3P3_CPU | Max | 3.6 V | same column prints only identical quantities in every other row |

## Rows excluded at the structural rule (all listed in `evidence/tables-raw.json`)

| doc | page | table | row | printed numeric cells | why |
|---|---:|---|---|---|---|
| `espressif_esp32-c3_series_datasheet.pdf` | 55 | Table 5-1. Absolute Maximum Ratings (p55) | Ioutput | Max=1000 mA | only one numeric cell in row (Min is a dash); no real wrong-column partner |
| `espressif_esp32-c3_series_datasheet.pdf` | 55 | Table 5-2. Recommended Operating Conditions (p55) | IVDD | Min=0.5 A | only one numeric cell in row (Typ and Max are dashes); no real wrong-column partner |
| `stmicroelectronics_vl53l0x_datasheet.pdf` | 17 | Table 4. I²C interface - timing characteristics (p17) | tLOW | Minimum=1.6 µs | only one numeric cell in row |
| `stmicroelectronics_vl53l0x_datasheet.pdf` | 17 | Table 4. I²C interface - timing characteristics (p17) | tHIGH | Minimum=0.6 µs | only one numeric cell in row |
| `stmicroelectronics_vl53l0x_datasheet.pdf` | 17 | Table 4. I²C interface - timing characteristics (p17) | tSP | Maximum=50 ns | only one numeric cell in row |
| `stmicroelectronics_vl53l0x_datasheet.pdf` | 17 | Table 4. I²C interface - timing characteristics (p17) | tBUF | Minimum=1.3 ms | only one numeric cell in row |
| `stmicroelectronics_vl53l0x_datasheet.pdf` | 17 | Table 4. I²C interface - timing characteristics (p17) | tHD.STA | Minimum=0.26 µs | only one numeric cell in row |
| `stmicroelectronics_vl53l0x_datasheet.pdf` | 17 | Table 4. I²C interface - timing characteristics (p17) | tSU.STA | Minimum=0.26 µs | only one numeric cell in row |
| `stmicroelectronics_vl53l0x_datasheet.pdf` | 17 | Table 4. I²C interface - timing characteristics (p17) | tSU.DAT | Minimum=50 ns | only one numeric cell in row |
| `stmicroelectronics_vl53l0x_datasheet.pdf` | 17 | Table 4. I²C interface - timing characteristics (p17) | tR | Maximum=120 ns | only one numeric cell in row |
| `stmicroelectronics_vl53l0x_datasheet.pdf` | 17 | Table 4. I²C interface - timing characteristics (p17) | tF | Maximum=120 ns | only one numeric cell in row |
| `stmicroelectronics_vl53l0x_datasheet.pdf` | 17 | Table 4. I²C interface - timing characteristics (p17) | tSU.STO | Minimum=0.6 µs | only one numeric cell in row |
| `stmicroelectronics_vl53l0x_datasheet.pdf` | 17 | Table 4. I²C interface - timing characteristics (p17) | Ci/o | Maximum=10 pF | only one numeric cell in row |
| `stmicroelectronics_vl53l0x_datasheet.pdf` | 17 | Table 4. I²C interface - timing characteristics (p17) | Cin | Maximum=4 pF | only one numeric cell in row |
| `texas-instruments_lm358_datasheet.pdf` | 4 | 5.1 Absolute Maximum Ratings (p4) | Supply voltage, VS = ([V+] – [V–]) | MAX=±20 or 40 V | parameter label is vertically merged over three condition sub-rows (not on the value lines); each value cell prints two quantities joined by 'or' |
| `texas-instruments_lm358_datasheet.pdf` | 4 | 5.1 Absolute Maximum Ratings (p4) | Differential input voltage, VID | MIN=−32 V; MAX=32 V | parameter label is vertically merged over condition sub-rows and not printed on the value lines |
| `texas-instruments_lm358_datasheet.pdf` | 4 | 5.1 Absolute Maximum Ratings (p4) | Input voltage, VI | MIN=−0.3 V; MAX=40 V | parameter label is vertically merged over three condition sub-rows ('Either input' is a second label column); not a single-row label |
| `texas-instruments_lm358_datasheet.pdf` | 4 | 5.1 Absolute Maximum Ratings (p4) | Duration of output short circuit (one amplifier) to ground at (or below) TA = 25°C, VS ≤ 15 V | MAX=Unlimited s | value is the word 'Unlimited', not a numeric quantity; one numeric column |
| `texas-instruments_lm358_datasheet.pdf` | 4 | 5.1 Absolute Maximum Ratings (p4) | Operating ambient temperature, TA | MIN=−55 °C; MAX=125 °C | parameter label is vertically merged over five condition sub-rows and not printed on the value lines |
| `texas-instruments_lm358_datasheet.pdf` | 4 | 5.1 Absolute Maximum Ratings (p4) | Operating virtual-junction temperature, TJ | MAX=150 °C | only one numeric cell in row (MIN is empty); no real wrong-column partner |
| `texas-instruments_lm358_datasheet.pdf` | 4 | 5.2 ESD Ratings (p4) | Electrostatic discharge V(ESD) [LM358B, LM358BA, LM2904B, LM2904BA] | VALUE=±2000 V | table prints a single numeric column (VALUE); a row has no second numeric column for a wrong-column partner |
| `texas-instruments_lm358_datasheet.pdf` | 4 | 5.2 ESD Ratings (p4) | Electrostatic discharge V(ESD) [LM158, LM258, LM358, LM158, LM258A, LM358A, LM2904, LM2904V] | VALUE=±500 V | table prints a single numeric column (VALUE); a row has no second numeric column for a wrong-column partner |
| `analog-devices_max30102_datasheet.pdf` | 2 | Electrical Characteristics (p2), table headed PARAMETER | SYMBOL | CONDITIONS | MIN | TYP | MAX | UNITS | Supply Current | TYP=600 µA; MAX=1200 µA | parameter label is vertically merged over two condition sub-rows (SpO2/HR mode and IR only mode), each repeating 600/1200; not a single-row label |
| `espressif_esp32-s3_series_datasheet.pdf` | 64 | Table 5-1. Absolute Maximum Ratings (p64) | Ioutput | Max=1500 mA | only one numeric cell in row (Min is a dash); no real wrong-column partner |
| `espressif_esp32-s3_series_datasheet.pdf` | 64 | Table 5-2. Recommended Operating Conditions (p64) | IVDD | Min=0.5 A | only one numeric cell in row (Typ and Max are dashes); no real wrong-column partner |

No row or cell was dropped for difficulty or for any engine result: every drop above follows from a stated rule, and every dropped cell is recorded here.

## Protocol amendments before freeze

- `evidence/protocol/protocol.v1.md` sha256 `f8b2d8510c83636f9c9d155092788d474d734b8467a5f58f4dd759ea73e0c2c5`
- `evidence/protocol/protocol.v2.md` sha256 `d48998db7bc3320f0ffecbfa6d625fde79b658e857ed705cf64ef9ab06a5158b`
- `evidence/protocol/protocol.md` sha256 `86d4a69cfd46f54bbfaf46eb75130533758e7fbd0528f58ea9c6a95414cd12a7`
- v1: original rules. v2 adds rule 8 (wrong controls must differ in quantity from the case, because repeated values across rows were found while transcribing). protocol.md adds Amendment 2 (cell-level wrong-row partner requirement). Both amendments were made before any gold hash was frozen and before any scoring run.
