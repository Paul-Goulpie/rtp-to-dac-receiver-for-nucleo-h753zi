#!/usr/bin/env python3
"""Run the real firmware in Renode and check the audio path end to end.

usage: run.py [--renode PATH] [--keep DIR] (or: make emu RENODE=PATH)

An emulated sender streams a 1 kHz tone in RTP over the emulated Ethernet, with
a clock 100 ppm faster than the board. The DAC output is recorded and checked.
"""
import argparse
import array
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
GROUP = '"01:00:5e:01:02:03" "239.1.2.3" 5004'


def cmd(line, run="0.06"):
    return [f'sysbus.usart3 WriteLine "{line}"', f'emulation RunFor "{run}"']


def scenario(out):
    s = [f"include @{HERE}/rtp-dac.resc",
         f"logFile @{out}/renode.log true",
         f"sysbus.usart3 CreateFileBackend @{out}/uart.txt true",
         'emulation RunFor "0.2"']
    s += cmd("log off") + cmd("rtp multicast 239.1.2.3")
    s += ['echo "FRAMES"', "sysbus.sender Received"]
    # 250 us packets, +100 ppm, no loss
    s += [f"sysbus.sender Start {GROUP} 12 100 0", 'emulation RunFor "0.3"',
          f'sysbus.dac Record "{out}/clean.raw"', 'emulation RunFor "0.5"',
          "sysbus.dac StopRecording"]
    s += cmd("stats") + cmd("status") + cmd("prof") + cmd("tasks")
    s += cmd("scope once", "0.4")
    # 1 packet lost out of 100
    s += ["sysbus.sender Stop", 'emulation RunFor "0.15"']
    s += cmd("stats reset")
    s += [f"sysbus.sender Start {GROUP} 12 100 100", 'emulation RunFor "0.3"']
    s += cmd("stats") + cmd("log", "0.1") + ["sysbus.sender Sent", "quit"]
    return "\n".join(s) + "\n"


def check(ok, text):
    print(("ok    " if ok else "FAIL  ") + text)
    return bool(ok)


def analyse(out, console):
    results = []
    uart = open(f"{out}/uart.txt", errors="replace").read()
    uart = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", uart)

    frames = console.split("FRAMES", 1)[-1]
    results.append(check("IGMP type 16 group 239.1.2.3" in frames, "IGMPv2 report sent for the group"))
    results.append(check("UDP to port 67" in frames, "DHCP discover sent"))

    raw = array.array("H")
    raw.frombytes(open(f"{out}/clean.raw", "rb").read())
    pcm = [(v - 32768) / 32768 for v in raw]
    n = len(pcm) // 48 * 48
    w = [2 * math.pi * i / 48 for i in range(48)]
    a = 2 / n * sum(pcm[i] * math.cos(w[i % 48]) for i in range(n))
    b = 2 / n * sum(pcm[i] * math.sin(w[i % 48]) for i in range(n))
    dc = sum(pcm[:n]) / n
    noise = sum((pcm[i] - dc - a * math.cos(w[i % 48]) - b * math.sin(w[i % 48])) ** 2
                for i in range(n)) / n
    amp = math.hypot(a, b)
    snr = 10 * math.log10(amp * amp / 2 / max(noise, 1e-20))
    want = 30000 / 32768 * 0.87
    results.append(check(n > 20000, f"{n} samples converted by the DAC"))
    results.append(check(abs(amp - want) < 0.005, f"1 kHz amplitude {amp:.3f} (expected {want:.3f})"))
    results.append(check(snr > 68, f"SNR {snr:.1f} dB (12-bit limit: about 72 dB at this level)"))

    stats = re.findall(r"lost (\d+), reordered (\d+), late (\d+).*?concealed (\d+) samples in (\d+) gaps, "
                       r"tick overruns (\d+), clock (-?[\d.]+) ppm", uart, re.S)
    results.append(check(len(stats) == 2, "both 'stats' reports received on the UART"))
    if len(stats) == 2:
        lost, _, late, conc, _, over, ppm = stats[0]
        results.append(check((lost, late, conc, over) == ("0",) * 4, "clean stream: nothing lost, late or concealed"))
        results.append(check(float(ppm) > 0, f"clock correction goes the right way ({ppm} ppm)"))
        lost, _, late, conc, gaps, over, _ = map(float, stats[1])
        results.append(check(lost > 5 and abs(conc - 12 * lost) <= 24 and late == 0 and over == 0,
                             f"1 % loss: {lost:.0f} packets lost, {conc:.0f} samples concealed in {gaps:.0f} gaps"))
    lat = re.search(r"([\d.]+) ms now", uart)
    # Read less than one second after the start, while the clock loop absorbs
    # 100 ppm: two samples of error are expected. tests/host checks the settled
    # value.
    results.append(check(lat and abs(float(lat.group(1)) - 1.0) < 0.08,
                         f"latency {lat.group(1) if lat else '?'} ms during clock acquisition"))
    scope = re.search(r"([\d.]+) Hz, peak ([\d.]+) %", uart)
    results.append(check(scope and abs(float(scope.group(1)) - 1000) < 2 and abs(float(scope.group(2)) - 100 * want) < 1,
                         f"scope measures {scope.group(0) if scope else 'nothing'}"))
    results.append(check("too long" not in uart, "no packet length warning"))
    results.append(check("PANIC" not in uart and "FAULT" not in uart, "no panic, no fault"))
    return all(results)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--renode", default=os.environ.get("RENODE", "renode"))
    ap.add_argument("--keep", help="directory for the logs and recordings")
    args = ap.parse_args()
    renode = shutil.which(args.renode)
    if renode is None:
        sys.exit("renode not found: set RENODE or use --renode")
    out = os.path.abspath(args.keep) if args.keep else tempfile.mkdtemp(prefix="rtp-dac-")
    os.makedirs(out, exist_ok=True)
    script = f"{out}/scenario.resc"
    with open(script, "w") as f:
        f.write(scenario(out))
    for name in ("uart.txt", "renode.log", "clean.raw"):
        if os.path.exists(f"{out}/{name}"):
            os.remove(f"{out}/{name}")
    p = subprocess.run([renode, "--console", "--disable-xwt", "--plain", "-e", f"include @{script}"],
                       cwd=os.path.dirname(os.path.realpath(renode)), stdin=subprocess.DEVNULL,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=600)
    with open(f"{out}/console.txt", "w") as f:
        f.write(p.stdout)
    if not os.path.exists(f"{out}/clean.raw"):
        sys.exit(p.stdout[-3000:] + "\nRenode did not run the scenario")
    ok = analyse(out, p.stdout)
    print(f"logs: {out}")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
