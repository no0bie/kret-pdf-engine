/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_ENCODING_H
#define BP_ENCODING_H
#include "bp_internal.h"
void bp_encoding_init(bp_doc *doc, bp_arena *arena, bp_val *font, uint32_t out[256]);
#endif
