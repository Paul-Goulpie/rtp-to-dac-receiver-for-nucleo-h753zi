#!/usr/bin/env python3
"""Check the whole chain: the sender board (emetteur-audio-adc-rtp-stm32f4) feeding this receiver.

usage: two_boards_test.py <receiver address> <sender address> [--seconds 20] [--only l16|opus]

The PC only drives both boards through their web API: the audio and PTP messages go from
one board to the other. The sender plays its digital test tones, so nothing has to be
wired to its inputs. L16 then Opus, with the recovered clock, then with the sender as PTP
master.
The previous settings are restored at the end.
"""
import argparse
import json
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

import numpy as np

FS = 48000
GROUPS = "239.1.2.3", "239.1.2.4"
TONES = 1000, 1700
failed = 0


def check(ok, text):
    global failed
    failed += not ok
    print(("ok    " if ok else "FAIL  ") + text, flush=True)


class Board:
    def __init__(self, host, header):
        self.host, self.header = host, header

    def post(self, path, **data):
        req = urllib.request.Request(f"http://{self.host}/api/{path}",
                                     urllib.parse.urlencode(data).encode(), {self.header: "1"})
        try:
            with urllib.request.urlopen(req, timeout=5) as r:
                return r.status
        except urllib.error.HTTPError as e:
            raise RuntimeError(f"{path} {data}: {e.read().decode()}") from None

    def get(self, path):
        with urllib.request.urlopen(f"http://{self.host}/api/{path}", timeout=5) as r:
            return r.read()

    def state(self):
        return json.loads(self.get("state"))

    def wait(self, condition, timeout):
        """Time until the condition holds on the state, None after the timeout"""
        t0 = time.time()
        while time.time() - t0 < timeout:
            if condition(self.state()):
                return time.time() - t0
            time.sleep(0.2)
        return None


def snr(raw, tone):
    """Level (dBFS) and SNR (dB) of the samples received, against the best sine at this frequency"""
    n = len(raw) // 3
    x = np.frombuffer(raw[:2 * n], "<i2").astype(float)
    w = 2 * np.pi * tone / FS * np.arange(n)
    m = np.column_stack([np.sin(w), np.cos(w), np.ones(n)])
    fit = m @ np.linalg.lstsq(m, x, rcond=None)[0]
    ac = fit - fit.mean()
    return (20 * np.log10(np.sqrt(2 * np.mean(ac ** 2)) / 32768 + 1e-12),
            10 * np.log10(np.mean(ac ** 2) / max(np.mean((x - fit) ** 2), 1e-12)))


def cpu_load(a, z):
    us = lambda k: (z[k] - a[k]) % 2 ** 32
    return 100 * (1 - us("idle_us") / us("run_us"))


def observe(rx, tx, name, seconds, ptp, snr_min=70):
    rx.post("stats/reset")
    tx.post("stats/reset")
    r0, t0 = rx.state(), tx.state()
    worst = between = 0
    always = True
    end = time.time() + seconds
    while time.time() < end:
        s = rx.state()
        always = always and all(c["active"] and bool(c["ptp"]) == ptp for c in s["ch"])
        if ptp and always:
            e = [c["ptp_error_us"] for c in s["ch"]]
            worst, between = max([worst] + [abs(v) for v in e]), max(between, abs(e[0] - e[1]))
        time.sleep(0.25)
    r, t = rx.state(), tx.state()
    check(always, f"{name}: both streams received all the time" + (", on the ptp time" if ptp else ""))
    if not all(c["active"] for c in r["ch"]):
        return
    print(f"  CPU: receiver {cpu_load(r0, r):.1f} %, sender {cpu_load(t0, t):.1f} %")
    if ptp:
        p = r["ptp"]
        print(f"  ptp: offset {p['offset_us']} us, noise {p['noise_us']} us, path delay {p['delay_us']} us, "
              f"crystal {p['ppm']} ppm; audio error worst {worst:.1f} us, between channels {between:.1f} us")
    if any(c["codec"] == "opus" for c in r["ch"]):
        print(f"  encoding {t['prof']['encode']} us, decoding {r['prof']['decode']} us (average, max); "
              + ", ".join(f"{(b['opus']['bytes'] - a['opus']['bytes']) * 8e-3 / ((t['run_us'] - t0['run_us']) % 2 ** 32 * 1e-6):.0f} kbit/s"
                          for a, b in zip(t0["ch"], t["ch"])))
    for i, c in enumerate(r["ch"]):
        level, ratio = snr(rx.get(f"scope?ch={i + 1}&n=4096"), TONES[i])
        print(f"  channel {i + 1}: latency {c['now_us']} us, margin avg/min/max {c['margin_us']} us, {c['packets']} packets, "
              f"lost {c['lost']}, late {c['late']}, concealed {c['concealed']}, resyncs {c['resyncs']}, "
              f"level {level:.2f} dBFS, SNR {ratio:.1f} dB")
        check(c["lost"] == c["late"] == c["concealed"] == c["resyncs"] == 0 and ratio > snr_min,
              f"{name}: channel {i + 1} without any gap")
    check(t["audio"]["lost"] == 0 and all(c["errors"] == 0 for c in t["ch"])
          and all(c["opus"]["dropped"] == c["opus"]["errors"] == 0 for c in t["ch"] if "opus" in c),
          f"{name}: sender without error")
    if ptp:
        check(worst < 20 and between < 5, f"{name}: aligned")


def minimum(ms):
    """Latency that the receiver needs (ms), with its minimum margin, at 480 MHz"""
    return ms + 0.25 + (82 + ms * 48 * 90 // 1000) / 48 + 1 / 48


def opus(rx, tx, seconds):
    def setup(frames, kbps=96, complexity=5, latency=None):
        for i in 0, 1:
            tx.post("audio", ch=i + 1, codec="opus", frame=int(frames[i] * 1000), kbps=kbps, complexity=complexity)
            rx.post("audio", ch=i + 1, codec="opus", latency=latency[i] if latency else 1000, margin=250)

    def locked():
        time.sleep(2)  # the change reaches the receiver, which starts again
        return rx.wait(lambda s: all(c["active"] and c["locked"] for c in s["ch"]), 40) is not None

    tx.post("audio", packet=250)
    cases = [((f, f), 96, 5) for f in (2.5, 5, 10, 20, 40, 60)]
    cases += [((60, 2.5), 96, 5), ((2.5, 20), 96, 5), ((2.5, 2.5), 96, 10), ((2.5, 2.5), 510, 10), ((60, 60), 510, 10),
              ((20, 20), 24, 5)]
    for frames, kbps, complexity in cases:
        setup(frames, kbps, complexity)
        name = f"opus {frames[0]} / {frames[1]} ms, {kbps} kbit/s, complexity {complexity}"
        check(locked(), f"{name}: locked")
        observe(rx, tx, name, seconds, False, 20)
        for i, c in enumerate(rx.state()["ch"]):
            check(abs(c.get("now_us", 0) / 1000 - minimum(frames[i])) < 0.3,
                  f"{name}: latency of channel {i + 1}, {minimum(frames[i]):.2f} ms expected")

    # L16 and Opus side by side, then every packet length of the sampling
    setup((2.5, 2.5))
    for b in tx, rx:
        b.post("audio", ch=2, codec="l16")
    check(locked(), "opus and l16: locked")
    observe(rx, tx, "opus and l16", seconds, False, 20)
    setup((2.5, 5))
    for packet in 125, 500, 250, 1000:
        tx.post("audio", packet=packet)
        if packet == 1000:  # 2.5 ms frames then leave every 2 or 3 ms
            rx.post("audio", ch=1, latency=5500)
        check(locked(), f"sampling by {packet} us: locked")
        observe(rx, tx, f"opus 2.5 / 5 ms, sampling by {packet} us", seconds / 2, False, 20)

    tx.post("audio", packet=250)

    # Settings changed while the stream plays. A long frame being encoded makes the first
    # short ones wait: some of them may be dropped.
    tx.post("stats/reset")
    for k in range(30):
        tx.post("audio", ch=1, frame=(2500, 60000, 5000, 20000, 10000, 40000)[k % 6], kbps=(32, 96, 256)[k % 3], complexity=k % 11)
        time.sleep(0.2)
    end = tx.state()["ch"]
    print("  frames dropped:", [c["opus"]["dropped"] for c in end], "encoded:", [c["opus"]["encoded"] for c in end])
    check(all(c["errors"] == c["opus"]["errors"] == 0 for c in end) and end[0]["opus"]["dropped"] < 30
          and end[1]["opus"]["dropped"] == 0, "settings of channel 1 changed 30 times: channel 2 not disturbed")
    setup((2.5, 2.5))
    check(locked(), "then both streams play again")

    tx.post("ptp", mode="master")
    rx.post("ptp", on=1)
    for frames in (2.5, 2.5), (20, 60):
        # The timestamps count the delay of the encoder, 2.5 ms, and the encoding takes time too
        latency = [int(1000 * (minimum(f) + 2.5 + 1 + 0.25 * f)) for f in frames]
        setup(frames, latency=latency)
        name = f"opus {frames[0]} / {frames[1]} ms at {latency[0]} / {latency[1]} us, sender as ptp master"
        t = rx.wait(lambda s: s["ptp"]["locked"] and all(c["active"] and c["ptp"] for c in s["ch"]), 60)
        check(t is not None, f"{name}: on its time")
        time.sleep(10)
        observe(rx, tx, name, seconds, True, 20)
    rx.post("ptp", on=0)
    tx.post("ptp", mode="off")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("receiver")
    p.add_argument("sender")
    p.add_argument("--seconds", type=float, default=20)
    p.add_argument("--only", choices=("l16", "opus"))
    a = p.parse_args()
    rx, tx = Board(a.receiver, "X-RTP-DAC"), Board(a.sender, "X-RTP-ADC")
    rx0, tx0 = rx.state(), tx.state()
    if rx0["name"] != "rtp-dac" or tx0["name"] != "rtp-adc":
        sys.exit("expected the receiver address, then the sender address")

    try:
        rx.post("ptp", on=0, domain=0)
        tx.post("ptp", mode="off", domain=0)
        for i in 0, 1:
            rx.post("ptp", ch=i + 1, ts_offset=0)
            rx.post("audio", ch=i + 1, codec="l16", latency=1000, margin=250)
            rx.post("rtp", ch=i + 1, mode="multicast", group=GROUPS[i], port=5004)
            tx.post("audio", ch=i + 1, input="tone", tone=TONES[i], gain=100)
            tx.post("rtp", ch=i + 1, on=1, dest=GROUPS[i], port=5004)
        if a.only != "l16" and "opus" in tx0["ch"][0]:
            opus(rx, tx, a.seconds)
            for i in 0, 1:
                tx.post("audio", ch=i + 1, codec="l16")
                rx.post("audio", ch=i + 1, codec="l16", latency=1000, margin=250)
        if a.only == "opus":
            return bool(failed)

        for packet in 125, 250, 500, 1000:
            latency = max(1000, packet + 750)
            tx.post("audio", packet=packet)
            for i in 0, 1:
                rx.post("audio", ch=i + 1, latency=latency)
            name = f"{packet} us packets, {latency} us, recovered clock"
            t = rx.wait(lambda s: all(c["active"] and c["locked"] for c in s["ch"]), 30)
            check(t is not None, f"{name}: locked")
            observe(rx, tx, name, a.seconds, False)

        tx.post("audio", packet=250)
        for i in 0, 1:
            rx.post("audio", ch=i + 1, latency=1000)
        tx.post("ptp", mode="master")
        rx.post("ptp", on=1)
        t = rx.wait(lambda s: s["ptp"]["locked"] and all(c["active"] and c["ptp"] for c in s["ch"]), 60)
        check(t is not None, f"sender as ptp master: receiver on its time after {t and round(t, 1)} s")
        time.sleep(10)  # convergence of the clock filter
        observe(rx, tx, "250 us packets, 1000 us, sender as ptp master", 2 * a.seconds, True)

        rx.post("stats/reset")
        tx.post("ptp", mode="off")
        t = rx.wait(lambda s: not s["ptp"]["locked"] and all(c["active"] and not c["ptp"] for c in s["ch"]), 30)
        check(t is not None, f"master stopped: back to the recovered clock after {t and round(t, 1)} s")
    finally:
        for b, old, ptp in (rx, rx0, dict(on=rx0["ptp"]["on"])), (tx, tx0, dict(mode=tx0["ptp"]["mode"])):
            b.post("ptp", domain=old["ptp"]["domain"], **ptp)
        tx.post("audio", packet=tx0["audio"]["packet_us"])
        for i, c in enumerate(tx0["ch"], 1):
            tx.post("rtp", ch=i, on=c["on"], dest=c["dest"], port=c["port"])
            if "opus" in c:
                o = c["opus"]
                tx.post("audio", ch=i, codec=c["codec"], frame=o["frame_us"], kbps=o["kbps"], complexity=o["complexity"])
            tx.post("audio", ch=i, input=c["input"], gain=c["gain"], **({"tone": c["tone"]} if c["tone"] else {}))
        for i, c in enumerate(rx0["ch"], 1):
            rx.post("audio", ch=i, codec=c["codec"], latency=c["latency_us"], margin=c["margin_min_us"])
            rx.post("ptp", ch=i, ts_offset=c["ts_offset"])
            rx.post("rtp", ch=i, mode=c["mode"], group=c["group"], port=c["port"] or 5002 + 2 * i)
    return bool(failed)


if __name__ == "__main__":
    main()
    print("all checks passed" if not failed else f"{failed} check(s) FAILED")
    sys.exit(bool(failed))
