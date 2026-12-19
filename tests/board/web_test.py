#!/usr/bin/env python3
"""Check the web interface of a real board, then measure its effect on the audio.

usage: web_test.py <board address> [--iface <PC interface>] [--seconds 30] [--packet 12]

Sets both channels to multicast, sends two streams with GStreamer, and compares the
audio counters without any request, with one page open, and with as many requests as
the board can serve. The previous stream settings and volumes are restored.

The PC also receives its own packets, with a kernel timestamp taken when they leave:
this tells the delays of the sender from those of the board.
"""
import argparse
import json
import multiprocessing
import socket
import statistics
import struct
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

GROUPS = "239.1.2.3", "239.1.2.4"
failed = 0


def check(ok, text):
    global failed
    failed += not ok
    print(("ok    " if ok else "FAIL  ") + text, flush=True)


class Board:
    def __init__(self, host):
        self.host = host

    def request(self, path, data=None, headers=None):
        if data is not None:
            data = urllib.parse.urlencode(data).encode()
        req = urllib.request.Request(f"http://{self.host}{path}", data, headers or {})
        try:
            with urllib.request.urlopen(req, timeout=5) as r:
                return r.status, r.read()
        except urllib.error.HTTPError as e:
            return e.code, e.read()

    def post(self, path, **data):
        return self.request(path, data, {"X-RTP-DAC": "1"})[0]

    def state(self):
        return json.loads(self.request("/api/state")[1])

    def raw(self, *parts, wait=3.0):
        """Send the parts in separate segments, return all that comes back"""
        with socket.create_connection((self.host, 80), timeout=wait) as s:
            for p in parts:
                s.sendall(p)
                time.sleep(0.02)
            out = b""
            try:
                while d := s.recv(65536):
                    out += d
            except (TimeoutError, ConnectionResetError):
                pass
            return out


def port_reuse(host):
    """Two connections from the same port: the board closes first and remembers the first one.
    Returns the time that the second one took"""
    port = None
    for _ in range(2):
        with socket.socket() as s:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            s.bind(("", port or 0))
            port = s.getsockname()[1]
            s.settimeout(10)
            t = time.time()
            s.connect((host, 80))
            s.sendall(b"GET /api/state HTTP/1.1\r\nConnection: close\r\n\r\n")
            while s.recv(4096):
                pass
            t = time.time() - t
        time.sleep(0.3)
    return t


def api(b):
    status, page = b.request("/")
    check(status == 200 and page[:2] == b"\x1f\x8b", f"page, {len(page)} bytes")
    s = b.state()
    check(len(s["ch"]) == 2, "state")
    status, data = b.request("/api/scope?ch=1&n=4096")
    check(status == 200 and len(data) == 3 * 4096, "scope samples")

    check(b.post("/api/audio", ch=2, volume=42, latency=2000, margin=500) == 200, "audio settings")
    c = b.state()["ch"][1]
    check((c["volume"], c["latency_us"], c["margin_min_us"]) == (42, 2000, 500), "audio settings applied")
    b.post("/api/audio", ch=2, tone=1000)
    time.sleep(0.2)
    data = b.request("/api/scope?ch=2&n=480")[1]
    pcm = memoryview(data[:960]).cast("h")
    check(b.state()["ch"][1]["tone"] == 1 and max(pcm) > 1000, "test tone")
    b.post("/api/audio", ch=2, tone=0)
    check(b.post("/api/rtp", ch=2, mode="multicast", group="239.1.2.9", port=5010) == 200, "multicast")
    c = b.state()["ch"][1]
    check((c["mode"], c["group"], c["port"]) == ("multicast", "239.1.2.9", 5010), "multicast applied")

    for path, data in (("rtp", dict(ch=3, mode="off")), ("rtp", dict(ch=1, mode="x")),
                       ("rtp", dict(ch=1, mode="multicast", group="10.0.0.1")),
                       ("rtp", dict(ch=1, mode="unicast", port=70000)),
                       ("audio", dict(ch=1, volume=101)), ("audio", dict(ch=1, latency="1e3")),
                       ("audio", dict(volume=1))):
        check(b.post("/api/" + path, **data) == 400, f"refused: {path} {data}")
    check(b.state()["ch"][0]["volume"] == s["ch"][0]["volume"], "refused settings change nothing")
    check(b.request("/api/audio", dict(ch=1, volume=1))[0] == 403, "refused without the X-RTP-DAC header")
    check(b.request("/nothing")[0] == 404, "unknown path")

    try:
        t = port_reuse(b.host)
        check(t < 5, f"a client that uses the same port again is served after {t:.1f} s")
    except OSError as e:
        check(False, f"a client that uses the same port again: {e}")
    get = b"GET /api/state HTTP/1.1\r\n"
    check(b.raw(get + b"Connection: close\r\n\r\n").startswith(b"HTTP/1.1 200"), "connection: close")
    check(b.raw(*[get[i:i + 5] for i in range(0, len(get), 5)], b"Connection: close\r\n\r\n")
          .startswith(b"HTTP/1.1 200"), "request in small pieces")
    check(b.raw(get + b"\r\n" + get + b"Connection: close\r\n\r\n").count(b"HTTP/1.1 200") == 2,
          "two requests in one segment")
    check(b.raw(b"nonsense\r\n\r\n").startswith(b"HTTP/1.1 400"), "nonsense")
    b.raw(b"A" * 20000, wait=1)
    check(b.request("/api/state")[0] == 200, "alive after an oversized request")
    idle = [socket.create_connection((b.host, 80), timeout=3) for _ in range(20)]
    check(b.request("/api/state")[0] == 200, "served despite 20 idle connections")
    for i in idle:
        i.close()
    for _ in range(50):  # response abandoned
        s = socket.create_connection((b.host, 80), timeout=3)
        s.sendall(b"GET /api/scope?ch=1 HTTP/1.1\r\n\r\n")
        s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, b"\1\0\0\0\0\0\0\0")
        s.close()
    check(b.request("/api/state")[0] == 200, "alive after 50 aborted requests")


def sender(group, freq, iface, n):
    caps = "audio/x-raw,format=S16BE,rate=48000,channels=1"
    line = (f"gst-launch-1.0 -q audiotestsrc is-live=true freq={freq} samplesperbuffer={n} ! {caps} ! "
            f"rtpL16pay pt=96 min-ptime={n * 1000000 // 48} max-ptime={n * 1000000 // 48} ! "
            f"udpsink host={group} port=5004 auto-multicast=true ttl-mc=1")
    return subprocess.Popen(line.split() + ([f"multicast-iface={iface}"] if iface else []))


def record(group, iface, stop, result):
    """Worst delay of the sender in us, relative to the median of each second"""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 22)
    s.setsockopt(socket.SOL_SOCKET, 35, 1)  # SO_TIMESTAMPNS
    s.bind((group, 5004))
    index = socket.if_nametoindex(iface) if iface else 0
    s.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP,
                 struct.pack("=4s4si", socket.inet_aton(group), b"\0" * 4, index))
    s.settimeout(0.2)
    seconds = {}
    first = None
    while not stop.is_set():
        try:
            data, extra, _, _ = s.recvmsg(2048, 64)
        except TimeoutError:
            continue
        sec, nsec = struct.unpack("qq", extra[0][2])
        ts = struct.unpack_from(">I", data, 4)[0]
        first = first or (sec, ts)
        t = (sec - first[0]) + nsec * 1e-9
        media = ((ts - first[1]) % 2 ** 32) / 48000
        seconds.setdefault(int(media), []).append((t - media) * 1e6)
    result.put((group, max(max(v) - statistics.median(v) for v in seconds.values()),
                sum(map(len, seconds.values()))))


class Load:
    """Requests in threads: the same as a page, or one after the other without pause"""

    def __init__(self, b, paths, count=1):
        self.b, self.stop, self.bytes, self.done, self.errors = b, threading.Event(), 0, 0, 0
        self.lock = threading.Lock()
        self.threads = [threading.Thread(target=self.run, args=p) for p in paths * count]
        for t in self.threads:
            t.start()

    def run(self, path, pause):
        while not self.stop.wait(pause):
            try:
                status, data = self.b.request(path)
                ok = status == 200
            except OSError:
                ok, data = False, b""
            with self.lock:
                self.done += ok
                self.errors += not ok
                self.bytes += len(data)

    def finish(self):
        self.stop.set()
        for t in self.threads:
            t.join()


def measure(b, name, seconds, iface, paths=(), count=1):
    b.post("/api/stats/reset")
    time.sleep(0.2)  # leave the reset itself out of the maxima
    b.post("/api/stats/reset")
    stop, result = multiprocessing.Event(), multiprocessing.Queue()
    recorders = [multiprocessing.Process(target=record, args=(g, iface, stop, result)) for g in GROUPS]
    for x in recorders:
        x.start()
    start = b.state()
    load = Load(b, list(paths), count)
    time.sleep(seconds)
    load.finish()
    end = b.state()
    stop.set()
    sent = {g: (late, n) for g, late, n in (result.get(timeout=10) for _ in GROUPS)}
    us = lambda k: (end[k] - start[k]) % 2 ** 32
    print(f"\n{name}: {load.done / seconds:.0f} requests/s, {load.bytes / seconds / 1e3:.0f} kB/s, "
          f"{load.errors} failed, CPU {100 * (1 - us('idle_us') / us('run_us')):.1f} %, "
          f"min. free heap {end['heap']}")
    for i, c in enumerate(end["ch"]):
        print(f"  channel {i + 1}: {c['packets']} packets, latency {c.get('now_us')} us, "
              f"margin avg/min {c['margin_us'][0]}/{c['margin_us'][1]} us, jitter {c['jitter_us']} us, "
              f"lost {c['lost']}, late {c['late']}, concealed {c['concealed']}, resyncs {c['resyncs']}")
        worst, (late, n) = c["margin_us"][0] - c["margin_us"][1], sent[GROUPS[i]]
        print(f"    worst delay {worst:.0f} us, of which sender {late:.0f} us ({n} packets seen), "
              f"rest {worst - late:.0f} us"
              + (" (packets too late are not measured by the board)" if c["late"] else ""))
    print("  time avg/max us: " + ", ".join(f"{k} {v[0]}/{v[1]}" for k, v in end["prof"].items()))
    print(f"  ethernet: {end['eth']}", flush=True)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("host")
    p.add_argument("--iface")
    p.add_argument("--seconds", type=float, default=30)
    p.add_argument("--packet", type=int, default=12, help="samples")
    a = p.parse_args()
    b = Board(a.host)
    before = b.state()["ch"]
    senders = []
    try:
        api(b)
        for ch, group in enumerate(GROUPS, 1):
            b.post("/api/audio", ch=ch, latency=1000, margin=250, volume=87)
            b.post("/api/rtp", ch=ch, mode="multicast", group=group, port=5004)
        senders = [sender(g, f, a.iface, a.packet) for g, f in zip(GROUPS, (440, 1000))]
        deadline = time.time() + 20
        while not all(c["locked"] and c["active"] for c in b.state()["ch"]):
            if time.time() > deadline:
                check(False, "both channels locked")
                return 1
            time.sleep(0.5)
        page = [("/api/state", 0.5), ("/api/scope?ch=1&n=4096", 0.25)]
        measure(b, "no request", a.seconds, a.iface)
        measure(b, "one page open", a.seconds, a.iface, page)
        measure(b, "flood, 2 clients on each path", a.seconds, a.iface,
                [("/", 0), ("/api/state", 0), ("/api/scope?ch=2&n=480", 0)], 2)
        measure(b, "no request again", a.seconds, a.iface)
    finally:
        for s in senders:
            s.terminate()
            s.wait()
        for i, c in enumerate(before):
            b.post("/api/audio", ch=i + 1, latency=c["latency_us"], margin=c["margin_min_us"],
                   volume=c["volume"])
            b.post("/api/rtp", ch=i + 1, mode=c["mode"], group=c["group"], port=c["port"] or 5004 + 2 * i)
    return failed != 0


if __name__ == "__main__":
    sys.exit(main())
