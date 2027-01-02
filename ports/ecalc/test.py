#!/usr/bin/env python3
"""Tests for ecalc: host accuracy, forced /tmp paging, and PDP-11 via neokb11-exec."""

import decimal
import os
import subprocess
import sys


def compute_ref_e(digits):
    """Independent reference value of e via Python's decimal module."""
    with decimal.localcontext() as ctx:
        ctx.prec = digits + 20
        s = decimal.Decimal(1).exp()
        text = str(s)
    assert text.startswith("2.")
    return text[2 : 2 + digits]


def run(cmd, check=True, timeout=60):
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    if check and r.returncode != 0:
        raise AssertionError(
            f"command failed ({r.returncode}): {cmd}\nstdout:\n{r.stdout}\nstderr:\n{r.stderr}"
        )
    return r


def extract_frac(stdout):
    line = stdout.strip()
    assert line.startswith("e = 2."), f"unexpected output prefix: {line[:40]!r}"
    return line[6:]


def test_host(host_bin):
    r = run([host_bin, "-T"])
    assert "self-test: ok" in r.stdout
    print("  PASS host self-test (-T)")

    r = run([host_bin, "-h"])
    assert "usage:" in r.stderr
    print("  PASS host help (-h)")

    for bad in (["-t", "0"], ["-t", "10", "-d", "10"], ["-m", "1"], ["-b", "999"]):
        r = run([host_bin, *bad], check=False)
        assert r.returncode == 2, f"expected rc=2 for {bad}, got {r.returncode}"
    print("  PASS host bad flags rejected")

    # Verify exact decimal digits against Python Decimal across small, medium, and paged runs.
    ref_5000 = compute_ref_e(5000)

    for terms, expect_len in ((1, 0), (2, 0), (4, 1), (5, 2), (10, 6), (100, 157), (1000, 2567)):
        r = run([host_bin, "-t", str(terms), "-q"])
        frac = extract_frac(r.stdout)
        assert len(frac) == expect_len, f"t={terms}: len {len(frac)} != {expect_len}"
        assert frac == ref_5000[:expect_len], f"t={terms}: digit mismatch"
    print("  PASS host accuracy (t=1..1000 vs Decimal)")

    # Target -d 5000 with forced /tmp paging (-m 2 frames = 2 KiB vs 3 KiB needed).
    r_ram = run([host_bin, "-d", "5000", "-m", "28", "-v"])
    r_tmp = run([host_bin, "-d", "5000", "-m", "2", "-v"])
    frac_ram = extract_frac(r_ram.stdout)
    frac_tmp = extract_frac(r_tmp.stdout)
    assert len(frac_ram) == 5000 and frac_ram == ref_5000
    assert frac_tmp == frac_ram, "forced /tmp paging output differed from RAM mode"
    assert "tmp_spills=0 tmp_loads=0" in r_ram.stderr, f"unexpected spills in RAM mode:\n{r_ram.stderr}"
    assert "tmp_spills=0 " not in r_tmp.stderr, f"expected /tmp spills with -m 2:\n{r_tmp.stderr}"
    print("  PASS host -d 5000 (RAM and forced /tmp paging match Decimal)")

    return frac_ram


def test_pdp11(pdp11_bin, kb11_exec, kb11_root, ref_5000):
    if not kb11_exec or not os.path.exists(kb11_exec):
        print("  SKIPPED pdp11 tests (KB11_EXEC not set or missing)")
        return
    if not kb11_root or not os.path.exists(kb11_root):
        print("  SKIPPED pdp11 tests (KB11_ROOT not set or missing)")
        return
    if not pdp11_bin or not os.path.exists(pdp11_bin):
        print("  SKIPPED pdp11 tests (PDP11_BIN not built; run make pdp11)")
        return

    with open(pdp11_bin, "rb") as f:
        hdr = f.read(16)
    magic = int.from_bytes(hdr[0:2], "little")
    text = int.from_bytes(hdr[2:4], "little")
    data = int.from_bytes(hdr[4:6], "little")
    bss = int.from_bytes(hdr[6:8], "little")
    assert magic in (0o407, 0o410, 0o411), f"unexpected a.out magic {oct(magic)}"
    if magic == 0o411:
        assert text < 65536, f"text too large: {text}"
        assert data + bss < 57344, f"data+bss leaves too little stack: {data}+{bss}"
    else:
        assert text + data + bss < 57344, f"combined I+D too large: {text}+{data}+{bss}"
    print(f"  PASS pdp11 a.out size (magic={oct(magic)} text={text} data={data} bss={bss})")

    exec_base = [
        kb11_exec,
        "--root",
        kb11_root,
        "--work",
        os.path.dirname(os.path.abspath(pdp11_bin)),
        "/work/" + os.path.basename(pdp11_bin),
    ]

    r = run([*exec_base, "-T"])
    assert "self-test: ok" in r.stdout, f"unexpected output: {r.stdout}\n{r.stderr}"
    print("  PASS pdp11 self-test (-T) via neokb11-exec")

    r = run([*exec_base, "-h"])
    assert "usage:" in r.stderr
    print("  PASS pdp11 help (-h) via neokb11-exec")

    r = run([*exec_base, "-t", "0"], check=False)
    assert r.returncode == 2
    print("  PASS pdp11 bad flags rejected via neokb11-exec")

    # Verify exact 5,000 digits on PDP-11 in both RAM mode and forced /tmp paging mode.
    r_ram = run([*exec_base, "-d", "5000", "-m", "28", "-v"])
    r_tmp = run([*exec_base, "-d", "5000", "-m", "2", "-v"])
    assert extract_frac(r_ram.stdout) == ref_5000, "pdp11 RAM 5000-digit mismatch"
    assert extract_frac(r_tmp.stdout) == ref_5000, "pdp11 paged 5000-digit mismatch"
    assert "tmp_spills=0 tmp_loads=0" in r_ram.stderr, f"unexpected spills:\n{r_ram.stderr}"
    assert "tmp_spills=0 " not in r_tmp.stderr, f"expected /tmp spills:\n{r_tmp.stderr}"
    print("  PASS pdp11 -d 5000 (RAM and forced /tmp paging exact vs Decimal)")


def main():
    host_bin = os.environ.get("HOST_BIN")
    pdp11_bin = os.environ.get("PDP11_BIN")
    kb11_exec = os.environ.get("KB11_EXEC")
    kb11_root = os.environ.get("KB11_ROOT")
    if not host_bin:
        print("HOST_BIN not set", file=sys.stderr)
        sys.exit(2)
    ref_5000 = test_host(host_bin)
    test_pdp11(pdp11_bin, kb11_exec, kb11_root, ref_5000)


if __name__ == "__main__":
    main()
