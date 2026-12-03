#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Generate tls/trust_anchors.c (BearSSL trust anchors) from the PEM files in tls/roots/.

    python tls/gen_anchors.py            regenerate tls/trust_anchors.c
    python tls/gen_anchors.py --check    verify the PEMs and that trust_anchors.c is up to date

Every PEM is checked against the SHA-256 fingerprint hard-coded below before anything is
generated. The PEMs were downloaded from each CA's own repository (URL column); none of them
comes from Mozilla's certdata or certifi. Pure Python, no dependencies.
"""
import base64
import hashlib
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOTS = HERE / "roots"
OUT = HERE / "trust_anchors.c"

# file stem: (expected SHA-256 of the DER certificate, source URL)
EXPECTED = {
    "isrg_root_x1": ("96BCEC06264976F37460779ACF28C5A7CFE8A3C0AAE11A8FFCEE05C0BDDF08C6", "https://letsencrypt.org/certs/isrgrootx1.pem"),
    "isrg_root_x2": ("69729B8E15A86EFC177A57AFB7171DFC64ADD28C2FCA8CF1507E34453CCB1470", "https://letsencrypt.org/certs/isrg-root-x2.pem"),
    "gts_root_r1": ("D947432ABDE7B7FA90FC2E6B59101B1280E0E1C7E4E40FA3C6887FFF57A7F4CF", "https://pki.goog/repo/certs/gtsr1.pem"),
    "gts_root_r2": ("8D25CD97229DBF70356BDA4EB3CC734031E24CF00FAFCFD32DC76EB5841C7EA8", "https://pki.goog/repo/certs/gtsr2.pem"),
    "gts_root_r3": ("34D8A73EE208D9BCDB0D956520934B4E40E69482596E8B6F73C8426B010A6F48", "https://pki.goog/repo/certs/gtsr3.pem"),
    "gts_root_r4": ("349DFA4058C5E263123B398AE795573C4E1313C83FE68F93556CD5E8031B3C7D", "https://pki.goog/repo/certs/gtsr4.pem"),
    "digicert_global_root_ca": ("4348A0E9444C78CB265E058D5E8944B4D84F9662BD26DB257F8934A443C70161", "https://cacerts.digicert.com/DigiCertGlobalRootCA.crt.pem"),
    "digicert_global_root_g2": ("CB3CCBB76031E5E0138F8DD39A23F9DE47FFC35E43C1144CEA27D46A5AB1CB5F", "https://cacerts.digicert.com/DigiCertGlobalRootG2.crt.pem"),
    "digicert_global_root_g3": ("31AD6648F8104138C738F39EA4320133393E3A18CC02296EF97C2AC9EF6731D0", "https://cacerts.digicert.com/DigiCertGlobalRootG3.crt.pem"),
    "globalsign_root_r46": ("4FA3126D8D3A11D1C4855A4F807CBAD6CF919D3A5A88B03BEA2C6372D93C40C9", "https://secure.globalsign.com/cacert/rootr46.crt"),
    "globalsign_root_e46": ("CBB9C44D84B8043E1050EA31A69F514955D7BFD2E2C6B49301019AD61D9F5058", "https://secure.globalsign.com/cacert/roote46.crt"),
    "globalsign_ecc_root_r5": ("179FBC148A3DD00FD24EA13458CC43BFA7F59C8182D783A513F6EBEC100C8924", "https://secure.globalsign.com/cacert/root-r5.crt"),
    "amazon_root_ca_1": ("8ECDE6884F3D87B1125BA31AC3FCB13D7016DE7F57CC904FE1CB97C6AE98196E", "https://www.amazontrust.com/repository/AmazonRootCA1.pem"),
    "amazon_root_ca_2": ("1BA5B2AA8C65401A82960118F80BEC4F62304D83CEC4713A19C39C011EA46DB4", "https://www.amazontrust.com/repository/AmazonRootCA2.pem"),
    "amazon_root_ca_3": ("18CE6CFE7BF14E60B2E347B8DFE868CB31D02EBB3ADA271569F50343B46DB3A4", "https://www.amazontrust.com/repository/AmazonRootCA3.pem"),
    "amazon_root_ca_4": ("E35D28419ED02025CFA69038CD623962458DA5C695FBDEA3C22B0BFB25897092", "https://www.amazontrust.com/repository/AmazonRootCA4.pem"),
    "usertrust_rsa": ("E793C9B02FD8AA13E21C31228ACCB08119643B749C898964B1746D46C3D4CBD2", "http://crt.sectigo.com/USERTrustRSACertificationAuthority.crt"),
    "usertrust_ecc": ("4FF460D54B9C86DABFBCFC5712E0400D2BED3FBC4D4FBDAA86E06ADCD2A9AD7A", "http://crt.sectigo.com/USERTrustECCCertificationAuthority.crt"),
    "sslcom_tls_rsa_2022": ("8FAF7D2E2CB4709BB8E0B33666BF75A5DD45B5DE480F8EA8D4BFE6BEBC17F2ED", "http://cert.ssl.com/SSLcom-TLS-Root-2022-RSA.cer"),
    "sslcom_tls_ecc_2022": ("C32FFD9F46F936D16C3673990959434B9AD60AAFBB9E7CF33654F144CC1BA143", "http://cert.ssl.com/SSLcom-TLS-Root-2022-ECC.cer"),
}

OIDS = {
    "2.5.4.3": "CN", "2.5.4.6": "C", "2.5.4.7": "L", "2.5.4.8": "ST", "2.5.4.10": "O", "2.5.4.11": "OU",
}
OID_RSA = "1.2.840.113549.1.1.1"
OID_EC = "1.2.840.10045.2.1"
CURVES = {"1.2.840.10045.3.1.7": ("BR_EC_secp256r1", 23), "1.3.132.0.34": ("BR_EC_secp384r1", 24), "1.3.132.0.35": ("BR_EC_secp521r1", 25)}


def tlv(b, o=0):
    """Parse one DER TLV at offset o: returns (tag, content_start, content_end)."""
    tag = b[o]
    l = b[o + 1]
    o += 2
    if l & 0x80:
        n = l & 0x7F
        l = int.from_bytes(b[o:o + n], "big")
        o += n
    return tag, o, o + l


def children(b, start, end):
    o = start
    while o < end:
        tag, s, e = tlv(b, o)
        yield tag, o, s, e
        o = e


def oid_str(b, s, e):
    first = b[s]
    parts = [first // 40, first % 40]
    v = 0
    for c in b[s + 1:e]:
        v = (v << 7) | (c & 0x7F)
        if not c & 0x80:
            parts.append(v)
            v = 0
    return ".".join(map(str, parts))


def parse(der):
    _, cs, ce = tlv(der, 0)
    kids = list(children(der, cs, ce))
    tbs_s, tbs_e = kids[0][2], kids[0][3]
    f = list(children(der, tbs_s, tbs_e))
    i = 1 if f[0][0] == 0xA0 else 0          # skip explicit [0] version
    validity, subject, spki = f[i + 3], f[i + 4], f[i + 5]
    not_after = None
    vk = list(children(der, validity[2], validity[3]))
    t = der[vk[1][2]:vk[1][3]].decode()
    not_after = ("20" if len(t) == 13 and int(t[:2]) < 50 else "19") + t if len(t) == 13 else t
    not_after = f"{not_after[0:4]}-{not_after[4:6]}-{not_after[6:8]}"
    dn_raw = der[subject[1]:subject[3]]
    names = []
    for _, _, rs, re_ in children(der, subject[2], subject[3]):
        for _, _, as_, ae in children(der, rs, re_):
            at = list(children(der, as_, ae))
            names.append((OIDS.get(oid_str(der, at[0][2], at[0][3]), "?"), der[at[1][2]:at[1][3]].decode("utf-8", "replace")))
    sk = list(children(der, spki[2], spki[3]))
    alg = list(children(der, sk[0][2], sk[0][3]))
    alg_oid = oid_str(der, alg[0][2], alg[0][3])
    bits = der[sk[1][2] + 1:sk[1][3]]          # drop unused-bits byte
    if alg_oid == OID_RSA:
        _, bs, be = tlv(bits, 0)
        n_, e_ = list(children(bits, bs, be))[:2]
        n = bits[n_[2]:n_[3]].lstrip(b"\0")
        e = bits[e_[2]:e_[3]].lstrip(b"\0")
        key = ("rsa", n, e)
    elif alg_oid == OID_EC:
        curve = CURVES[oid_str(der, alg[1][2], alg[1][3])]
        key = ("ec", curve, bits)
    else:
        raise SystemExit(f"unsupported key algorithm {alg_oid}")
    return dn_raw, ", ".join(f"{k}={v}" for k, v in names), not_after, key


def carray(name, data):
    lines = []
    for i in range(0, len(data), 12):
        lines.append("\t" + ", ".join(f"0x{c:02X}" for c in data[i:i + 12]))
    return f"static const unsigned char {name}[] = {{\n" + ",\n".join(lines) + "\n};\n"


def generate():
    items = []
    for stem in sorted(EXPECTED):
        pem = (ROOTS / f"{stem}.pem").read_text()
        der = base64.b64decode(re.sub(r"-----[A-Z ]+-----|\s", "", pem))
        fp = hashlib.sha256(der).hexdigest().upper()
        want, url = EXPECTED[stem]
        if fp != want:
            raise SystemExit(f"{stem}: fingerprint mismatch\n  have {fp}\n  want {want}")
        dn, subj, na, key = parse(der)
        items.append((stem, fp, url, dn, subj, na, key))
    extra = sorted(p.stem for p in ROOTS.glob("*.pem") if p.stem not in EXPECTED)
    if extra:
        raise SystemExit(f"PEM files without an expected fingerprint: {extra}")

    o = ["/* SPDX-License-Identifier: GPL-3.0-or-later\n * Copyright (C) 2026 NTF307 and NTOS contributors */\n",
         "/* GENERATED by tls/gen_anchors.py from the PEMs in tls/roots. Do not edit.\n *\n"
         " * Root CA trust store. Each certificate was downloaded from its CA's own repository\n"
         " * (no Mozilla certdata / certifi) and verified against the SHA-256 below before generation.\n *\n"
         " * | # | Subject | Source | SHA-256 | notAfter |\n * |---|---|---|---|---|\n"]
    for i, (stem, fp, url, dn, subj, na, key) in enumerate(items):
        o.append(f" * | {i} | {subj} | {url} | {fp} | {na} |\n")
    o.append(" *\n * Not included: roots expiring before 2030 (GlobalSign Root R3 2029, AAA Certificate Services 2028).\n */\n")
    o.append('#include "tls_trust.h"\n\n')
    for i, (stem, fp, url, dn, subj, na, key) in enumerate(items):
        o.append(carray(f"TA{i}_DN", dn))
        if key[0] == "rsa":
            o.append(carray(f"TA{i}_RSA_N", key[1]))
            o.append(carray(f"TA{i}_RSA_E", key[2]))
        else:
            o.append(carray(f"TA{i}_EC_Q", key[2]))
    o.append("\nconst br_x509_trust_anchor ntos_tls_anchors[] = {\n")
    for i, (stem, fp, url, dn, subj, na, key) in enumerate(items):
        o.append(f"\t/* {subj} */\n\t{{ {{ (unsigned char *)TA{i}_DN, sizeof TA{i}_DN }}, BR_X509_TA_CA, {{\n")
        if key[0] == "rsa":
            o.append(f"\t\tBR_KEYTYPE_RSA, {{ .rsa = {{ (unsigned char *)TA{i}_RSA_N, sizeof TA{i}_RSA_N,\n"
                     f"\t\t\t(unsigned char *)TA{i}_RSA_E, sizeof TA{i}_RSA_E }} }} }} }},\n")
        else:
            o.append(f"\t\tBR_KEYTYPE_EC, {{ .ec = {{ {key[1][0]}, (unsigned char *)TA{i}_EC_Q, sizeof TA{i}_EC_Q }} }} }} }},\n")
    o.append(f"}};\n\nconst size_t ntos_tls_anchors_num = {len(items)};\n")
    return "".join(o)


if __name__ == "__main__":
    text = generate()
    if "--check" in sys.argv:
        if not OUT.exists() or OUT.read_text() != text:
            sys.exit("tls/trust_anchors.c is stale: run python tls/gen_anchors.py")
        print(f"OK: {len(EXPECTED)} roots verified, trust_anchors.c up to date")
    else:
        OUT.write_text(text, newline="\n")
        print(f"wrote {OUT} ({len(EXPECTED)} roots, {len(text)} bytes of source)")
