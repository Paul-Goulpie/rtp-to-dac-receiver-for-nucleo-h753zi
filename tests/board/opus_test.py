#!/usr/bin/env python3
"""Check the Opus decoder of a real board with two GStreamer streams.

usage: opus_test.py <board address> [--seconds 10] [--margin 2000] [--bitrate 96000]

Plays each frame size on both channels, without loss and then with 3 % of the packets
dropped, and checks the counters, the latency and the samples sent to the DAC. Then a
voice stream with redundancy, a change of codec while playing, and damaged packets.
Uses unicast on ports 5004 and 5006. The previous settings are put back.

The margin leaves time for the delays of the PC, which is not a real-time system.
"""
import argparse
import json
import math
import random
import socket
import struct
import subprocess
import sys
import time
import urllib.parse
import urllib.request

FREQS = 440, 1000
PORTS = 5004, 5006
failed = 0


def check(ok, text):
    global failed
    failed += not ok
    print(("  ok    " if ok else "  FAIL  ") + text, flush=True)


class Board:
    def __init__(self, host):
        self.host = host

    def get(self, path):
        with urllib.request.urlopen(f"http://{self.host}{path}", timeout=5) as r:
            return r.read()

    def post(self, path, **data):
        req = urllib.request.Request(f"http://{self.host}{path}", urllib.parse.urlencode(data).encode(),
                                     {"X-RTP-DAC": "1"})
        urllib.request.urlopen(req, timeout=5).read()

    def state(self):
        return json.loads(self.get("/api/state"))

    def wait(self, what, test, timeout=15):
        end = time.time() + timeout
        while not test(s := self.state()):
            if time.time() > end:
                check(False, "timeout: " + what)
                return s
            time.sleep(0.1)
        return s

    def snr(self, ch, freq):
        """Distance in dB between the samples of the DAC and a pure tone"""
        data = self.get(f"/api/scope?ch={ch}&n=4096")
        x = memoryview(data[:8192]).cast("h")
        n = 4096 // 1200 * 1200  # whole periods of both tones
        w = 2 * math.pi * freq / 48000
        a = 2 / n * sum(x[i] * math.cos(w * i) for i in range(n))
        b = 2 / n * sum(x[i] * math.sin(w * i) for i in range(n))
        e = sum((x[i] - a * math.cos(w * i) - b * math.sin(w * i)) ** 2 for i in range(n)) / n
        return 10 * math.log10((a * a + b * b) / 2 / (e + 1e-9) + 1e-9)


def sender(host, port, freq, frame, bitrate=96000, kind="restricted-lowdelay", loss=0.0, extra="",
           codec="opus", channels=1):
    n = int(frame * 48)
    src = f"audiotestsrc is-live=true freq={freq} volume=0.5 samplesperbuffer={n} ! audio/x-raw,"
    if codec == "opus":
        src += (f"format=S16LE,rate=48000,channels={channels} ! opusenc frame-size={frame:g} bitrate={bitrate} "
                f"audio-type={kind} {extra} ! rtpopuspay pt=97 ! ")
    else:
        src += (f"format=S16BE,rate=48000,channels=1 ! rtpL16pay pt=96 min-ptime={n * 1000000 // 48} "
                f"max-ptime={n * 1000000 // 48} ! ")
    line = f"gst-launch-1.0 -q {src}identity drop-probability={loss} ! udpsink host={host} port={port}"
    return subprocess.Popen(line.split())


def run(b, frames, seconds, name, opus=True, **kw):
    """One stream for each channel. Returns the state at the end, and the SNR of each."""
    senders = [sender(b.host, p, f, fr, **kw) for p, f, fr in zip(PORTS, FREQS, frames)]
    try:
        b.wait("streams", lambda s: all(c["active"] for c in s["ch"]))
        time.sleep(0.5)
        b.post("/api/stats/reset")
        start = b.state()
        time.sleep(seconds)
        end = b.state()
        snr = [b.snr(i + 1, f) for i, f in enumerate(FREQS)]
    finally:
        for s in senders:
            s.terminate()
            s.wait()
    us = lambda k: (end[k] - start[k]) % 2 ** 32
    print(f"{name}: CPU {100 * (1 - us('idle_us') / us('run_us')):.1f} %, decode avg/max "
          f"{end['prof']['decode']} us, conceal {end['prof']['hide']} us, tick {end['prof']['tick']} us")
    for i, c in enumerate(end["ch"]):
        o = c.get("opus", {})
        print(f"  channel {i + 1}: {c['packets']} packets, latency {c['now_us'] / 1000:.2f} ms, margin "
              f"avg/min {c['margin_us'][0]:.0f}/{c['margin_us'][1]:.0f} us, {c['ppm']:+.1f} ppm, "
              f"SNR {snr[i]:.1f} dB, lost {c['lost']}, concealed {c['concealed']} in {c['gaps']} gaps, "
              f"late {c['late']}, resyncs {c['resyncs']}, {o}")
    b.wait("end of the streams", lambda s: not any(c["active"] for c in s["ch"]))
    return end, snr


def clean(end, snr, frames, margin, floor=20):
    for i, c in enumerate(end["ch"]):
        want = frames[i] * 1000 + margin + c["decode_us"] + 21
        o = c["opus"]
        check(c["lost"] == o["hidden"] == o["errors"] == c["concealed"] == c["resyncs"] == 0 and
              o["decoded"] > 0, f"channel {i + 1} without any gap")
        check(abs(c["now_us"] - want) < 400, f"channel {i + 1} latency, {want / 1000:.2f} ms expected")
        check(snr[i] > floor, f"channel {i + 1} plays its tone")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("host")
    p.add_argument("--seconds", type=float, default=10)
    p.add_argument("--margin", type=int, default=2000, help="us")
    p.add_argument("--bitrate", type=int, default=96000)
    a = p.parse_args()
    b = Board(a.host)
    before = b.state()["ch"]
    try:
        for ch in 1, 2:
            b.post("/api/audio", ch=ch, codec="opus", latency=1000, margin=a.margin, volume=87)
            b.post("/api/rtp", ch=ch, mode="unicast", port=PORTS[ch - 1])
        for frame in 2.5, 5, 10, 20, 40, 60:
            f = frame, frame
            clean(*run(b, f, a.seconds, f"{frame:g} ms", bitrate=a.bitrate), f, a.margin)
            end, _ = run(b, f, a.seconds, f"{frame:g} ms, 3 % loss", bitrate=a.bitrate, loss=0.03)
            for i, c in enumerate(end["ch"]):
                o, n = c["opus"], int(frame * 48)
                check(c["lost"] > 0 and abs(o["hidden"] - c["lost"]) <= 2, f"channel {i + 1} losses concealed")
                check(abs(c["concealed"] - o["hidden"] * n) <= 2 * n and c["gaps"] <= o["hidden"] and
                      c["resyncs"] == 0, f"channel {i + 1} in time: {c['concealed']} samples, {o['hidden']} x {n}")
        f = 60, 2.5
        clean(*run(b, f, a.seconds, "60 ms and 2.5 ms"), f, a.margin)
        # A packet must fit in one Ethernet frame: 60 ms at 256 kbit/s would not
        for frame in 2.5, 20, 60:
            f = frame, frame
            clean(*run(b, f, a.seconds, f"{frame:g} ms, stereo", bitrate=256000 if frame < 60 else 128000, channels=2), f, a.margin)
        f = 2.5, 20
        end, _ = run(b, f, a.seconds, "2.5 ms and 20 ms, 3 % loss", loss=0.03)
        check(all(abs(c["concealed"] - c["opus"]["hidden"] * n) <= 2 * n
                  for c, n in zip(end["ch"], (120, 960))), "different lengths, losses concealed in time")

        for ch in 1, 2:
            b.post("/api/audio", ch=ch, latency=50000)
        end, _ = run(b, (20, 20), a.seconds, "voice, 10 % loss, 50 ms", bitrate=24000, kind="voice", loss=0.1,
                     extra="inband-fec=true packet-loss-percentage=20")
        check(all(c["opus"]["fec"] > c["opus"]["hidden"] / 2 for c in end["ch"]), "redundancy used")

        for ch in 1, 2:
            b.post("/api/audio", ch=ch, codec="l16", latency=1000)
        end, snr = run(b, (0.25, 0.25), a.seconds, "back to L16, 250 us", codec="l16")
        check(all(c["lost"] == c["concealed"] == 0 for c in end["ch"]) and min(snr) > 50, "L16 still plays")

        print("damaged packets")
        b.post("/api/audio", ch=1, codec="opus")
        uptime = b.state()["uptime"]
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        r = random.Random(1)
        for i in range(20000):
            payload = r.randbytes(r.choice((0, 1, 2, 10, 100, 1460)))
            s.sendto(struct.pack(">BBHII", 0x80, 97, i & 0xFFFF, i * 120, 1) + payload, (b.host, PORTS[0]))
            if i % 4 == 3:
                time.sleep(0.001)
        c = b.state()["ch"][0]
        check(c["malformed"] > 0 and b.state()["uptime"] >= uptime, f"alive, {c['malformed']} refused, {c['opus']}")
        f = 2.5, 2.5
        b.post("/api/audio", ch=2, codec="opus")
        clean(*run(b, f, a.seconds, "2.5 ms again"), f, a.margin)
    finally:
        for i, c in enumerate(before):
            b.post("/api/audio", ch=i + 1, codec=c["codec"], latency=c["latency_us"], margin=c["margin_min_us"],
                   volume=c["volume"])
            b.post("/api/rtp", ch=i + 1, mode=c["mode"], group=c["group"], port=c["port"] or PORTS[i])
    print(f"{failed} check(s) FAILED" if failed else "all checks passed")
    return failed != 0


if __name__ == "__main__":
    sys.exit(main())
