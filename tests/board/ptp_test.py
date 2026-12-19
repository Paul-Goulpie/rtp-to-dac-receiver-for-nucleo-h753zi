#!/usr/bin/env python3
"""Check the PTP slave of a real board, with this PC as master and as sender.

usage: sudo ptp_test.py <board address> --iface <PC interface> [--seconds 30]
                        [--packet 48] [--latency 5000]

Root is only used to open UDP ports 319 and 320, then dropped. No other PTP program
may run on the PC. The master dates its messages with the kernel (software
timestamps, tens of microseconds of jitter): this checks the operation, not the accuracy
the board can reach with a hardware master.

Both channels receive a stream whose timestamps follow the PTP time. The previous
settings are restored at the end.
"""
import argparse
import json
import math
import multiprocessing
import os
import socket
import statistics
import struct
import sys
import time
import urllib.parse
import urllib.request

PTP_GROUP = "224.0.1.129"
GROUPS = "239.1.2.3", "239.1.2.4"
IDENTITY = b"\x02\x00\x00\xff\xfe\x00\x00\x01"
SO_TIMESTAMPING = 37
TWO_STEP = 2
failed = 0


def check(ok, text):
    global failed
    failed += not ok
    print(("ok    " if ok else "FAIL  ") + text, flush=True)


def now():
    return time.clock_gettime_ns(time.CLOCK_REALTIME)


# --- master -------------------------------------------------------------------

def open_sockets(iface):
    address = struct.pack("=4s4si", b"\0" * 4, b"\0" * 4, socket.if_nametoindex(iface))
    socks = []
    for port in 319, 320:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.bind(("", port))
        s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, address)
        s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_LOOP, 0)
        s.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, struct.pack(
            "=4s4si", socket.inet_aton(PTP_GROUP), b"\0" * 4, socket.if_nametoindex(iface)))
        s.setblocking(False)
        socks.append(s)
    igmp = socket.socket(socket.AF_INET, socket.SOCK_RAW, socket.IPPROTO_IGMP)
    igmp.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, address)
    igmp.setsockopt(socket.IPPROTO_IP, socket.IP_OPTIONS, b"\x94\x04\0\0")  # router alert
    socks.append(igmp)
    # software timestamps, sent and received, without the packet itself
    socks[0].setsockopt(socket.SOL_SOCKET, SO_TIMESTAMPING, 1 << 1 | 1 << 3 | 1 << 4 | 1 << 11)
    return socks


def igmp_report(igmp):
    """Linux joins in IGMPv3, which some switches ignore: they then keep the answers of the
    board from this PC. Repeated, since these switches forget a member after a few minutes."""
    group = socket.inet_aton(PTP_GROUP)
    total = 0x1600 + sum(struct.unpack(">HH", group))
    total = (total & 0xFFFF) + (total >> 16)
    igmp.sendto(struct.pack(">BBH4s", 0x16, 0, ~total & 0xFFFF, group), (PTP_GROUP, 0))


def kernel_time(extra):
    for level, kind, data in extra:
        if level == socket.SOL_SOCKET and kind == SO_TIMESTAMPING:
            sec, nsec = struct.unpack_from("qq", data)
            return sec * 10 ** 9 + nsec
    return None


def message(kind, body, seq, log, flags=0):
    control = {0: 0, 8: 2, 9: 3}.get(kind, 5)
    return struct.pack(">BBHBxH8x4x8sHHBb", kind, 2, 34 + len(body), 0, flags << 8, IDENTITY, 1,
                       seq, control, log) + body


def stamp(ns):
    return struct.pack(">HII", 0, ns // 10 ** 9, ns % 10 ** 9)


def master(socks, log_sync, shift, stop):
    """shift: shared value, ns added to the clock of the PC"""
    event, general, igmp = socks
    seq, next_sync, next_announce, next_report = 0, 0.0, 0.0, 0.0
    while not stop.is_set():
        t = time.monotonic()
        if t >= next_report:
            next_report = t + 30
            igmp_report(igmp)
        if t >= next_announce:
            next_announce = t + 1
            general.sendto(message(11, stamp(0) + struct.pack(">hxBBBHB8sHB", 37, 128, 248, 0xFE,
                                                              0xFFFF, 128, IDENTITY, 0, 0xA0),
                                   seq, 0), (PTP_GROUP, 320))
        if t >= next_sync:
            next_sync = t + 2.0 ** log_sync
            seq = (seq + 1) & 0xFFFF
            event.sendto(message(0, stamp(0), seq, log_sync, TWO_STEP), (PTP_GROUP, 319))
        try:
            while True:
                t1 = kernel_time(event.recvmsg(512, 512, socket.MSG_ERRQUEUE)[1])
                if t1 is not None:
                    general.sendto(message(8, stamp(t1 + shift.value), seq, log_sync), (PTP_GROUP, 320))
        except BlockingIOError:
            pass
        try:
            while True:
                data, extra, _, _ = event.recvmsg(512, 512)
                t4 = kernel_time(extra)
                if len(data) >= 44 and data[0] & 15 == 1 and t4 is not None:
                    general.sendto(message(9, stamp(t4 + shift.value) + data[20:30],
                                           struct.unpack_from(">H", data, 30)[0], 0),
                                   (PTP_GROUP, 320))
        except BlockingIOError:
            pass
        try:
            while True:
                general.recv(512)
        except BlockingIOError:
            pass
        time.sleep(0.001)


# --- senders ------------------------------------------------------------------

def sender(iface, samples, shift, offset, stop):
    """Same signal on both groups. offset: added to the timestamps of the second one"""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF,
                 struct.pack("=4s4si", b"\0" * 4, b"\0" * 4, socket.if_nametoindex(iface)))
    pcm = [round(16000 * math.sin(2 * math.pi * i / 48)) for i in range(48 + samples)]
    payloads = [struct.pack(f">{samples}h", *pcm[i:i + samples]) for i in range(48)]
    start = (now() + shift.value) * 48 // 10 ** 6 // samples * samples + samples
    seq = 0
    while not stop.is_set():
        wait = (start + samples) * 10 ** 6 // 48 - shift.value - now()  # the last sample exists
        if wait > 0:
            time.sleep(wait / 1e9)
        elif wait < -10 ** 9:  # the time has been set
            start = (now() + shift.value) * 48 // 10 ** 6 // samples * samples
        for i, group in enumerate(GROUPS):
            ts = (start + (offset.value if i else 0)) & 0xFFFFFFFF
            s.sendto(struct.pack(">BBHII", 0x80, 96, seq, ts, 0x50 + i) + payloads[start % 48],
                     (group, 5004))
        seq = (seq + 1) & 0xFFFF
        start += samples


# --- board --------------------------------------------------------------------

class Board:
    def __init__(self, host):
        self.host = host

    def post(self, path, **data):
        req = urllib.request.Request(f"http://{self.host}/api/{path}",
                                     urllib.parse.urlencode(data).encode(), {"X-RTP-DAC": "1"})
        try:
            with urllib.request.urlopen(req, timeout=5) as r:
                return r.status
        except urllib.error.HTTPError as e:
            return e.code

    def state(self):
        with urllib.request.urlopen(f"http://{self.host}/api/state", timeout=5) as r:
            return json.load(r)

    def wait(self, condition, timeout):
        """Time until the condition holds on the state, None after the timeout"""
        t0 = time.time()
        while time.time() - t0 < timeout:
            if condition(self.state()):
                return time.time() - t0
            time.sleep(0.2)
        return None


def on_ptp(s):
    return all(c["active"] and c["ptp"] for c in s["ch"])


def adaptive(s):
    return all(c["active"] and not c["ptp"] for c in s["ch"])


def cpu_load(first, last):
    us = lambda k: (last[k] - first[k]) % 2 ** 32
    return 100 * (1 - us("idle_us") / us("run_us"))


def observe(b, name, seconds):
    b.post("stats/reset")
    first = b.state()
    noise, offsets, errors, between, always = [], [], [], [], True
    end = time.time() + seconds
    while time.time() < end:
        s = b.state()
        always = always and s["ptp"]["locked"] and on_ptp(s)
        if not always:
            break
        noise.append(s["ptp"]["noise_us"])
        offsets.append(abs(s["ptp"]["offset_us"]))
        e = [c["ptp_error_us"] for c in s["ch"]]
        errors += map(abs, e)
        between.append(abs(e[0] - e[1]))
        time.sleep(0.25)
    s = b.state()
    check(always, f"{name}: locked all the time")
    if not always:
        return
    p = s["ptp"]
    print(f"  ptp: master offset worst {max(offsets):.1f} us, mean {statistics.mean(noise):.1f} us, path delay "
          f"{p['delay_us']} us, crystal {p['ppm']} ppm, {p['syncs']} syncs, {p['spikes']} spikes")
    print(f"  CPU {cpu_load(first, s):.1f} %, time avg/max us: "
          + ", ".join(f"{k} {v[0]}/{v[1]}" for k, v in s["prof"].items()))
    print(f"  audio: error worst {max(errors):.1f} us, between the channels worst {max(between):.1f} us, "
          f"mean {statistics.mean(between):.2f} us")
    for i, c in enumerate(s["ch"]):
        print(f"  channel {i + 1}: latency {c['now_us']} us, margin avg/min {c['margin_us'][0]}/"
              f"{c['margin_us'][1]} us, lost {c['lost']}, late {c['late']}, concealed {c['concealed']}, "
              f"resyncs {c['resyncs']}")
        check(c["resyncs"] == 0, f"{name}: no resync on channel {i + 1}")
    check(max(between) < 5, f"{name}: both channels aligned")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("host")
    p.add_argument("--iface", required=True)
    p.add_argument("--seconds", type=float, default=30)
    p.add_argument("--packet", type=int, default=48, help="samples")
    p.add_argument("--latency", type=int, default=5000, help="us")
    a = p.parse_args()
    socks = open_sockets(a.iface)
    if os.geteuid() == 0 and "SUDO_UID" in os.environ:
        os.setgroups([])
        os.setgid(int(os.environ["SUDO_GID"]))
        os.setuid(int(os.environ["SUDO_UID"]))

    b = Board(a.host)
    before = b.state()
    shift, offset = multiprocessing.Value("q", 0), multiprocessing.Value("q", 0)
    stop_sender = multiprocessing.Event()
    running = []

    def start_master(log_sync):
        stop = multiprocessing.Event()
        x = multiprocessing.Process(target=master, args=(socks, log_sync, shift, stop), daemon=True)
        x.start()
        running.append((x, stop))

    def stop_master():
        x, stop = running.pop()
        stop.set()
        x.join()

    tx = multiprocessing.Process(target=sender, args=(a.iface, a.packet, shift, offset, stop_sender), daemon=True)
    try:
        b.post("ptp", on=0, domain=0)
        for ch, group in enumerate(GROUPS, 1):
            b.post("audio", ch=ch, latency=a.latency, margin=250)
            b.post("ptp", ch=ch, ts_offset=0)
            b.post("rtp", ch=ch, mode="multicast", group=group, port=5004)
        tx.start()
        start_master(0)
        check(b.wait(adaptive, 10) is not None, "ptp off: recovered clock")
        first = b.state()
        for _ in range(40):  # the same requests as observe()
            time.sleep(0.25)
            last = b.state()
        print(f"  CPU {cpu_load(first, last):.1f} %")
        check(b.post("ptp", on=1) == 200, "ptp on")
        t = b.wait(lambda s: s["ptp"]["locked"], 30)
        check(t is not None, f"locked after {t} s")
        check(b.state()["ptp"].get("master") == "020000.fffe.000001", "master identity")
        t = b.wait(on_ptp, 10)
        check(t is not None, f"both channels on the ptp time after {t} s more")
        time.sleep(10)
        observe(b, "1 sync/s", a.seconds)
        stop_master()
        start_master(-3)
        time.sleep(10)
        observe(b, "8 sync/s", a.seconds)

        offset.value = 1000000
        check(b.wait(lambda s: s["ch"][0]["ptp"] and not s["ch"][1]["ptp"], 10) is not None,
              "unrelated timestamps on channel 2: recovered clock there only")
        b.post("ptp", ch=2, ts_offset=1000000)
        check(b.wait(on_ptp, 10) is not None, "offset declared: back on the ptp time")
        offset.value = 0
        b.post("ptp", ch=2, ts_offset=0)
        check(b.wait(on_ptp, 10) is not None, "offset removed")

        b.post("audio", ch=1, latency=max(250, a.packet * 1000 // 48))
        check(b.wait(lambda s: not s["ch"][0]["ptp"] and s["ch"][0]["ptp_margin"] < 4, 10) is not None,
              "latency too short for the packets: recovered clock")
        b.post("audio", ch=1, latency=a.latency)
        check(b.wait(on_ptp, 10) is not None, "latency restored")

        b.post("stats/reset")
        stop_master()
        t = b.wait(adaptive, 20)
        s = b.state()
        check(t is not None and s["ptp"]["state"] != "locked", f"master stopped: recovered clock after {t} s")
        check(all(c["resyncs"] == 0 for c in s["ch"]), "without any resync")
        start_master(-3)
        check(b.wait(on_ptp, 30) is not None, "master back")
        shift.value = 3600 * 10 ** 9
        time.sleep(5)
        check(b.wait(on_ptp, 30) is not None, "time of the master set one hour forward")
        b.post("ptp", domain=3)
        check(b.wait(lambda s: s["ptp"]["state"] == "no master", 10) is not None, "other domain: no master")
        b.post("ptp", domain=0)
        check(b.wait(on_ptp, 30) is not None, "domain restored")
        check(b.post("ptp", on=2) == 400 and b.post("ptp", domain=128) == 400, "invalid settings refused")
        for _ in range(10):
            b.post("ptp", on=0)
            b.post("ptp", on=1)
        check(b.wait(on_ptp, 30) is not None, "stopped and started 10 times")
        b.post("ptp", on=0)
        check(b.wait(adaptive, 5) is not None, "ptp off: recovered clock")
    finally:
        stop_sender.set()
        while running:
            stop_master()
        old = before["ptp"]
        b.post("ptp", on=old["on"], domain=old["domain"])
        for i, c in enumerate(before["ch"], 1):
            b.post("audio", ch=i, latency=c["latency_us"], margin=c["margin_min_us"])
            b.post("ptp", ch=i, ts_offset=c["ts_offset"])
            b.post("rtp", ch=i, mode=c["mode"], group=c["group"], port=c["port"] or 5002 + 2 * i)
    print(f"{failed} check(s) FAILED" if failed else "all checks passed")
    return failed != 0


if __name__ == "__main__":
    sys.exit(main())
