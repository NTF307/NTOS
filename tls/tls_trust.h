/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Compiled-in root CA trust store (generated, see tls/gen_anchors.py). */
#ifndef NTOS_TLS_TRUST_H
#define NTOS_TLS_TRUST_H

#include <stddef.h>
#include "bearssl.h"

extern const br_x509_trust_anchor ntos_tls_anchors[];
extern const size_t ntos_tls_anchors_num;

#endif
