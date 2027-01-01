#!/usr/bin/env python3
"""Tests for iperf1nh: host loopback (all 6 modes) and PDP-11 via neokb11-exec."""

import os
import re
import socket
import subprocess
import sys
import time


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def run(cmd, check=True, timeout=15):
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    if check and r.returncode != 0:
        raise AssertionError(
            f"command failed ({r.returncode}): {cmd}\nstdout:\n{r.stdout}\nstderr:\n{r.stderr}"
        )
    return r


def start_server(host_bin, port, extra=()):
    srv = subprocess.Popen(
        [host_bin, "-s", "-1", "-p", str(port), *extra],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    line = srv.stdout.readline()
    if "listening" not in line:
        out, err = srv.communicate(timeout=5)
        raise AssertionError(f"server did not listen: {line!r} {out}\n{err}")
    return srv


def test_mode(host_bin, label, client_args, patterns, server_extra=()):
    port = free_port()
    srv = start_server(host_bin, port, server_extra)
    try:
        cli = run([host_bin, "-c", "127.0.0.1", "-p", str(port), *client_args], timeout=15)
        srv_out, srv_err = srv.communicate(timeout=10)
        assert srv.returncode == 0, f"{label}: server failed ({srv.returncode}): {srv_err}"
        for pat in patterns:
            assert re.search(pat, cli.stdout), (
                f"{label}: missing {pat!r} in client output:\n{cli.stdout}\nserver:\n{srv_out}"
            )
        print(f"  PASS {label}")
        return cli.stdout
    finally:
        if srv.poll() is None:
            srv.kill()
            srv.wait()


def test_host(host_bin):
    r = run([host_bin, "-T"])
    assert "self-test: ok" in r.stdout
    print("  PASS host self-test (-T)")

    r = run([host_bin, "-h"])
    assert "usage:" in r.stderr
    print("  PASS host help (-h)")

    r = run([host_bin, "-c", "127.0.0.1", "-u", "-b"], check=False)
    assert r.returncode == 2
    print("  PASS bad flags rejected")

    # Client -w 4K must not shrink the server's receive buffer (which stalls
    # Linux loopback in TCP persist at ~100 KB/s).
    out = test_mode(
        host_bin,
        "TCP TX (-t 1 -w 4K, server default buf)",
        ["-t", "1", "-l", "4K", "-w", "4K"],
        [r"TCP TX", r"sender:", r"receiver:.* [MG]B/s"],
    )
    m = re.search(r"local_buf=(\d+)/(\d+)\s+remote_buf=(\d+)/(\d+)", out)
    assert m, f"missing buf summary:\n{out}"
    loc_rcv, rem_rcv = int(m.group(2)), int(m.group(4))
    assert rem_rcv > loc_rcv, f"server rcvbuf ({rem_rcv}) was shrunk to client -w ({loc_rcv})"

    # Server -s -w overrides the server's own buffers independently of client -w.
    out_sw = test_mode(
        host_bin,
        "TCP TX (-s -w 64K vs client -w 4K)",
        ["-t", "1", "-l", "4K", "-w", "4K"],
        [r"TCP TX", r"sender:", r"receiver:"],
        server_extra=("-w", "64K"),
    )
    m = re.search(r"remote_buf=(\d+)/(\d+)", out_sw)
    assert m and int(m.group(1)) >= 65536 and int(m.group(2)) >= 65536, (
        f"server -w 64K did not apply:\n{out_sw}"
    )

    test_mode(
        host_bin,
        "TCP TX (-t 1 -w 8K)",
        ["-t", "1", "-l", "4K", "-w", "8K"],
        [r"TCP TX", r"sender:", r"receiver:"],
    )
    test_mode(
        host_bin,
        "TCP RX (-R -t 1)",
        ["-R", "-t", "1", "-l", "4K"],
        [r"TCP RX", r"receiver:"],
    )
    test_mode(
        host_bin,
        "TCP BIDIR (-b -t 1)",
        ["-b", "-t", "1", "-l", "2K"],
        [r"TCP BIDIR", r"sender:", r"receiver:"],
    )
    test_mode(
        host_bin,
        "TCP RTT (-r -n 200 -l 64)",
        ["-r", "-n", "200", "-l", "64"],
        [r"TCP RTT", r"RTT: 200 round-trips", r"avg=.*ms"],
    )
    test_mode(
        host_bin,
        "UDP TX (-u -t 1 -l 1024 -B 5000)",
        ["-u", "-t", "1", "-l", "1024", "-B", "5000"],
        [r"UDP TX", r"sender:.*pkts", r"receiver:.*loss="],
    )
    test_mode(
        host_bin,
        "UDP RX (-u -R -t 1 -l 1024 -B 5000)",
        ["-u", "-R", "-t", "1", "-l", "1024", "-B", "5000"],
        [r"UDP RX", r"sender:.*pkts", r"receiver:.*loss="],
    )


def test_pdp11(pdp11_bin, kb11_exec, kb11_root):
    if not kb11_exec or not os.path.exists(kb11_exec):
        print("  SKIPPED pdp11 tests (KB11_EXEC not set or missing)")
        return
    if not kb11_root or not os.path.exists(kb11_root):
        print("  SKIPPED pdp11 tests (KB11_ROOT not set or missing)")
        return
    if not pdp11_bin or not os.path.exists(pdp11_bin):
        print("  SKIPPED pdp11 tests (PDP11_BIN not built; run make pdp11)")
        return

    # Check 2.11BSD a.out header sizes (text and data+bss must fit in 64 KiB).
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

    r = run([*exec_base, "-c", "127.0.0.1", "-u", "-b"], check=False)
    assert r.returncode == 2
    print("  PASS pdp11 bad flags rejected via neokb11-exec")


def main():
    host_bin = os.environ.get("HOST_BIN")
    pdp11_bin = os.environ.get("PDP11_BIN")
    kb11_exec = os.environ.get("KB11_EXEC")
    kb11_root = os.environ.get("KB11_ROOT")
    if not host_bin:
        print("HOST_BIN not set", file=sys.stderr)
        sys.exit(2)
    test_host(host_bin)
    test_pdp11(pdp11_bin, kb11_exec, kb11_root)


if __name__ == "__main__":
    main()
