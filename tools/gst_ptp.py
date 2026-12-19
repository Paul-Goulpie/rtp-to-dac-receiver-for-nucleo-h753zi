#!/usr/bin/env python3
"""Send a test tone with GStreamer, with RTP timestamps that follow the PTP time (AES67).

usage: gst_ptp.py <group or address> --iface <PC interface> [--clock realtime | <domain>]
                  [--port 5004] [--packet 12 | --opus 2.5] [--freq 440]

--clock realtime: the PTP master runs on this PC and distributes its system time.
--clock <domain>: the master is elsewhere, GStreamer synchronizes to it (default: 0).

gst-launch-1.0 cannot do this: the timestamp offset depends on the start time.
"""
import argparse
import socket
import sys

import gi
gi.require_version("Gst", "1.0")
gi.require_version("GstNet", "1.0")
from gi.repository import GLib, Gst, GstNet  # noqa: E402


def get_clock(name, iface):
    if name == "realtime":
        clock = Gst.SystemClock.obtain()
        clock.set_property("clock-type", Gst.ClockType.REALTIME)
        return clock
    if not GstNet.ptp_init(GstNet.PTP_CLOCK_ID_NONE, [iface]):
        sys.exit("the PTP support of GStreamer cannot start")
    clock = GstNet.PtpClock.new("ptp", int(name))
    print("waiting for the PTP master", flush=True)
    if not clock.wait_for_sync(30 * Gst.SECOND):
        sys.exit("no PTP master")
    return clock


def main():
    p = argparse.ArgumentParser()
    p.add_argument("host")
    p.add_argument("--iface", required=True)
    p.add_argument("--clock", default="0")
    p.add_argument("--port", type=int, default=5004)
    p.add_argument("--packet", type=int, default=12, help="samples, 12 = 250 us")
    p.add_argument("--opus", choices=("2.5", "5", "10", "20", "40", "60"), help="Opus frames, ms")
    p.add_argument("--freq", type=float, default=440)
    a = p.parse_args()
    if a.clock != "realtime" and not a.clock.isdigit():
        p.error("--clock: realtime or a PTP domain number")
    if a.iface not in (name for _, name in socket.if_nameindex()):
        p.error(f"no network interface {a.iface}")

    Gst.init(None)
    clock = get_clock(a.clock, a.iface)
    if a.opus:
        a.packet = int(float(a.opus) * 48)
    ptime = a.packet * 10 ** 6 // 48
    pay = (f"audio/x-raw,format=S16LE,rate=48000,channels=1 ! opusenc frame-size={a.opus} bitrate=96000 "
           "audio-type=restricted-lowdelay ! rtpopuspay name=pay pt=97 ! " if a.opus else
           "audio/x-raw,format=S16BE,rate=48000,channels=1 ! "
           f"rtpL16pay name=pay pt=96 min-ptime={ptime} max-ptime={ptime} ! ")
    # processing-deadline: live sinks wait 20 ms by default, and the packets would be late
    pipeline = Gst.parse_launch(
        f"audiotestsrc is-live=true freq={a.freq} samplesperbuffer={a.packet} ! "
        f"{pay}udpsink host={a.host} port={a.port} auto-multicast=true ttl-mc=1 "
        f"multicast-iface={a.iface} processing-deadline=0")

    # Choose the start time, to know the timestamp that goes with it
    pipeline.use_clock(clock)
    pipeline.set_start_time(Gst.CLOCK_TIME_NONE)
    base = clock.get_time() // Gst.MSECOND * Gst.MSECOND  # a whole number of samples
    pipeline.set_base_time(base)
    pipeline.get_by_name("pay").set_property("timestamp-offset", base * 48 // 10 ** 6 % 2 ** 32)

    loop = GLib.MainLoop()
    errors = []

    def on_error(_, message):
        errors.append(message.parse_error()[0].message)
        loop.quit()

    bus = pipeline.get_bus()
    bus.add_signal_watch()
    bus.connect("message::error", on_error)
    pipeline.set_state(Gst.State.PLAYING)
    try:
        loop.run()
    except KeyboardInterrupt:
        pass
    pipeline.set_state(Gst.State.NULL)
    return errors[0] if errors else 0


if __name__ == "__main__":
    sys.exit(main())
