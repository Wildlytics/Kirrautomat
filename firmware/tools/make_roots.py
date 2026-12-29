#!/usr/bin/env python3
"""Erzeugt include/roots.h mit den Stammzertifikaten von Google Trust Services
(GTS Root R1-R4) aus https://pki.goog/roots.pem. Aufruf: make_roots.py roots.pem roots.h"""
import re, subprocess, sys

src, dst = sys.argv[1], sys.argv[2]
pem = open(src, encoding="utf-8", errors="ignore").read()
blocks = re.findall(r"-----BEGIN CERTIFICATE-----.+?-----END CERTIFICATE-----", pem, re.S)
keep = []
for b in blocks:
    subj = subprocess.run(["openssl", "x509", "-noout", "-subject"], input=b.encode(), capture_output=True).stdout.decode()
    if re.search(r"CN\s*=\s*GTS Root R[1-4]\b", subj):
        keep.append((subj.strip(), b))
names = sorted(s for s, _ in keep)
print("Gefunden:", *names, sep="\n  ")
if len(keep) < 2:
    sys.exit("FEHLER: GTS-Stammzertifikate nicht gefunden")
with open(dst, "w") as f:
    f.write("// Automatisch erzeugt aus https://pki.goog/roots.pem – nicht von Hand ändern\n#pragma once\n")
    f.write('static const char ROOTS_PEM[] = R"PEM(\n')
    f.write("\n".join(b for _, b in keep))
    f.write('\n)PEM";\n')
