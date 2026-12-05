#!/usr/bin/env python3
"""What receive diversity costs in CPU (docs/RX-DIVERSITY.md, "CPU").

Runs one mercury station listening (LISTEN ON: the control decoder, the
payload decoder and the MFSK call listeners all running), fed band noise on
its FIFO input, and measures its CPU over a window.  With --diversity it is
given a [diversity] section and the same kind of noise over UDP at 48 kHz,
as GQRX would send, so the extra receiver's decoders run too.

    utils/diversity_cpu.py ./mercury                  # diversity off
    utils/diversity_cpu.py ./mercury --diversity      # on
    utils/diversity_cpu.py /path/to/mercuryv2/mercury # another build, off

Prints the station's CPU as a percentage of one core (user + system, from
/proc/<pid>/stat), averaged over --seconds after a warm-up.  Linux only.
Plain Python 3, no packages: it runs on a Raspberry Pi as it is.
"""
import argparse
import os
import random
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

FS = 8000
BLOCK = 160                 # 20 ms at 8 kHz
NOISE_RMS = 1000.0          # int16 units: about -30 dBFS


def noise_block(n, rng):
    return [int(max(-32768, min(32767, rng.gauss(0.0, NOISE_RMS)))) for _ in range(n)]


def feed_fifo(path, stop, seed):
    """8 kHz s32le band noise into the station's capture FIFO, paced."""
    rng = random.Random(seed)
    with open(path, "wb", buffering=0) as f:
        nxt = time.monotonic()
        while not stop.is_set():
            f.write(struct.pack("<%di" % BLOCK, *[s << 16 for s in noise_block(BLOCK, rng)]))
            nxt += BLOCK / FS
            d = nxt - time.monotonic()
            if d > 0:
                time.sleep(d)


def drain_fifo(path, stop):
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK)
    try:
        while not stop.is_set():
            try:
                os.read(fd, 65536)
            except BlockingIOError:
                pass
            time.sleep(0.02)
    finally:
        os.close(fd)


def feed_udp(port, stop, seed):
    """48 kHz S16LE mono noise, 20 ms a datagram, as GQRX sends it."""
    rng = random.Random(seed)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    nxt = time.monotonic()
    while not stop.is_set():
        s.sendto(struct.pack("<%dh" % (BLOCK * 6), *noise_block(BLOCK * 6, rng)), ("127.0.0.1", port))
        nxt += BLOCK / FS
        d = nxt - time.monotonic()
        if d > 0:
            time.sleep(d)


def cpu_ticks(pid):
    with open("/proc/%d/stat" % pid) as f:
        fields = f.read().rsplit(")", 1)[1].split()
    return int(fields[11]) + int(fields[12])        # utime + stime


def free_port(kind):
    s = socket.socket(socket.AF_INET, kind)
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def control(port, cmd):
    """Send cmd; everything the station says in the next second (its reply
    may come after unsolicited lines such as REGISTERED)."""
    with socket.create_connection(("127.0.0.1", port), timeout=10) as c:
        c.sendall(cmd.encode() + b"\r")
        c.settimeout(1)
        got = b""
        try:
            while True:
                b = c.recv(256)
                if not b:
                    break
                got += b
        except socket.timeout:
            pass
        return got.decode(errors="replace")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("mercury", help="the mercury binary")
    ap.add_argument("--diversity", action="store_true", help="enable [diversity] and feed its UDP input")
    ap.add_argument("--seconds", type=float, default=60.0, help="measurement window (default 60)")
    ap.add_argument("--warmup", type=float, default=10.0, help="ignored at the start (default 10)")
    a = ap.parse_args()

    tmp = tempfile.mkdtemp(prefix="mercury-cpu-")
    rx, tx = os.path.join(tmp, "rx.fifo"), os.path.join(tmp, "tx.fifo")
    os.mkfifo(rx)
    os.mkfifo(tx)
    ini = os.path.join(tmp, "mercury.ini")
    udp = free_port(socket.SOCK_DGRAM)
    with open(ini, "w") as f:
        if a.diversity:
            f.write("[diversity]\nenabled = true\nudp_port = %d\nudp_bind = 127.0.0.1\n"
                    "sample_rate = 48000\nchannels = 1\n" % udp)
    base = free_port(socket.SOCK_STREAM)
    while base > 65400:
        base = free_port(socket.SOCK_STREAM)

    stop = threading.Event()
    threads = [threading.Thread(target=feed_fifo, args=(rx, stop, 1), daemon=True)]
    threads[0].start()
    log = open(os.path.join(tmp, "mercury.log"), "w")
    p = subprocess.Popen([os.path.abspath(a.mercury), "-x", "fifo", "-i", rx, "-o", tx,
                          "-p", str(base), "-b", str(base + 100), "-m", "1", "-C", ini],
                         stdout=log, stderr=subprocess.STDOUT)
    try:
        t = threading.Thread(target=drain_fifo, args=(tx, stop), daemon=True)
        t.start()
        threads.append(t)
        if a.diversity:
            t = threading.Thread(target=feed_udp, args=(udp, stop, 2), daemon=True)
            t.start()
            threads.append(t)
        for _ in range(100):                   # wait for the control port
            try:
                control(base, "MYCALL CPUTEST")
                break
            except OSError:
                if p.poll() is not None:
                    sys.exit("mercury exited; see %s" % log.name)
                time.sleep(0.1)
        r = control(base, "LISTEN ON")
        if "OK" not in r:
            print("LISTEN ON -> %r" % r, file=sys.stderr)
        time.sleep(a.warmup)
        hz = os.sysconf("SC_CLK_TCK")
        c0, t0 = cpu_ticks(p.pid), time.monotonic()
        time.sleep(a.seconds)
        c1, t1 = cpu_ticks(p.pid), time.monotonic()
        pct = 100.0 * (c1 - c0) / hz / (t1 - t0)
        print("%s diversity=%s: %.1f %% of one core (listening, %.0f s)"
              % (a.mercury, "on" if a.diversity else "off", pct, t1 - t0))
    finally:
        stop.set()
        p.terminate()
        try:
            p.wait(timeout=20)
        except subprocess.TimeoutExpired:
            p.kill()
        log.close()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
