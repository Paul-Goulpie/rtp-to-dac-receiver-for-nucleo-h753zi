#!/usr/bin/env python3
"""Run the real firmware in Renode and check the audio path end to end.

usage: run.py [--renode PATH] [--keep DIR] (or: make emu RENODE=PATH)

Two emulated senders stream 1 kHz and 2 kHz tones in RTP over the emulated
Ethernet, on two groups and the same port. Their clocks are 100 ppm faster and
60 ppm slower than the board. Both DAC outputs are recorded and checked.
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
GROUP2 = '"01:00:5e:01:02:04" "239.1.2.4" 5004'


def cmd(line, run="0.06"):
    return [f'sysbus.usart3 WriteLine "{line}"', f'emulation RunFor "{run}"']


def scenario(out):
    s = [f"include @{HERE}/rtp-dac.resc",
         f"logFile @{out}/renode.log true",
         f"sysbus.usart3 CreateFileBackend @{out}/uart.txt true",
         'emulation RunFor "0.2"']
    s += cmd("log off") + cmd("rtp multicast 239.1.2.3") + cmd("rtp 2 multicast 239.1.2.4 5004")
    s += ['echo "FRAMES"', "sysbus.sender Received"]
    # 250 us packets, no loss
    s += [f"sysbus.sender Start {GROUP} 12 100 0", f"sysbus.sender2 Start {GROUP2} 12 -60 0",
          'emulation RunFor "0.3"',
          f'sysbus.dac Record 1 "{out}/clean1.raw"', f'sysbus.dac Record 2 "{out}/clean2.raw"', 'emulation RunFor "0.5"',
          "sysbus.dac StopRecording",
          'emulation RunFor "2"'] # clock acquisition
    s += cmd("stats") + cmd("status") + cmd("prof") + cmd("tasks")
    s += cmd("scope once", "0.4") + cmd("scope 2 once", "0.4")
    # 1 packet lost out of 100 on channel 1 only
    s += ["sysbus.sender Stop", 'emulation RunFor "0.15"']
    s += cmd("stats reset")
    s += [f"sysbus.sender Start {GROUP} 12 100 100", 'emulation RunFor "0.3"']
    s += cmd("stats") + cmd("log", "0.1") + ["sysbus.sender Sent", "quit"]
    return "\n".join(s) + "\n"


def check(ok, text):
    print(("ok    " if ok else "FAIL  ") + text)
    return bool(ok)


def tone(path, khz):
    """Number of samples, amplitude of the tone, ratio to everything else in dB"""
    raw = array.array("H")
    with open(path, "rb") as f:
        raw.frombytes(f.read())
    pcm = [(v - 32768) / 32768 for v in raw]
    n = len(pcm) // 48 * 48
    cos = [math.cos(2 * math.pi * khz * i / 48) for i in range(48)]
    sin = [math.sin(2 * math.pi * khz * i / 48) for i in range(48)]
    a = 2 / n * sum(pcm[i] * cos[i % 48] for i in range(n))
    b = 2 / n * sum(pcm[i] * sin[i % 48] for i in range(n))
    dc = sum(pcm[:n]) / n
    noise = sum((pcm[i] - dc - a * cos[i % 48] - b * sin[i % 48]) ** 2 for i in range(n)) / n
    amp = math.hypot(a, b)
    return n, amp, 10 * math.log10(amp * amp / 2 / max(noise, 1e-20))


def analyse(out, console):
    results = []
    uart = open(f"{out}/uart.txt", errors="replace").read()
    uart = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", uart)

    frames = console.split("FRAMES", 1)[-1]
    results.append(check("IGMP type 16 group 239.1.2.3" in frames and "IGMP type 16 group 239.1.2.4" in frames,
                         "IGMPv2 reports sent for both groups"))
    results.append(check("UDP to port 67" in frames, "DHCP discover sent"))

    want = 30000 / 32768 * 0.87
    for ch in (1, 2):
        n, amp, snr = tone(f"{out}/clean{ch}.raw", ch)
        results.append(check(n > 20000, f"channel {ch}: {n} samples converted by the DAC"))
        results.append(check(abs(amp - want) < 0.005, f"channel {ch}: {ch} kHz amplitude {amp:.3f} (expected {want:.3f})"))
        results.append(check(snr > 68, f"channel {ch}: SNR {snr:.1f} dB (12-bit limit: about 72 dB at this level)"))

    stats = re.findall(r"lost (\d+), reordered (\d+), late (\d+).*?concealed (\d+) samples in (\d+) gaps, "
                       r"tick overruns (\d+), clock (-?[\d.]+) ppm", uart, re.S)
    results.append(check(len(stats) == 4, "both 'stats' reports received on the UART, two channels each"))
    if len(stats) == 4:
        for ch in (1, 2):
            lost, _, late, conc, _, over, _ = stats[ch - 1]
            results.append(check((lost, late, conc, over) == ("0",) * 4,
                                 f"channel {ch}: clean stream, nothing lost, late or concealed"))
        # The emulation adds about the same 35 ppm to both: compare them. The loops
        # are still settling, hence the tolerance; tests/host checks the final value.
        ppm = [float(stats[i][6]) for i in (0, 1)]
        results.append(check(abs(ppm[0] - ppm[1] - 160) < 50,
                             f"independent clocks: corrections {ppm[0]:.0f} and {ppm[1]:.0f} ppm (160 apart expected)"))
        lost, _, late, conc, gaps, over, _ = map(float, stats[2])
        results.append(check(lost > 5 and abs(conc - 12 * lost) <= 24 and late == 0 and over == 0,
                             f"1 % loss: {lost:.0f} packets lost, {conc:.0f} samples concealed in {gaps:.0f} gaps"))
        lost, _, late, conc, _, over, _ = stats[3]
        results.append(check((lost, late, conc, over) == ("0",) * 4, "losses of channel 1 do not touch channel 2"))
    # Read less than three seconds after the start, while the clock loop absorbs the
    # offset: two samples of error are expected. tests/host checks the settled
    # value.
    for ch, lat in enumerate(re.findall(r"([\d.]+) ms now", uart) or ["0"], 1):
        results.append(check(abs(float(lat) - 1.0) < 0.08, f"channel {ch}: latency {lat} ms during clock acquisition"))
    for ch in (1, 2):
        scope = re.search(rf"channel {ch}: ([\d.]+) Hz, peak ([\d.]+) %", uart)
        results.append(check(scope and abs(float(scope.group(1)) - 1000 * ch) < 2 * ch
                             and abs(float(scope.group(2)) - 100 * want) < 1,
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
    for name in ("uart.txt", "renode.log", "clean1.raw", "clean2.raw"):
        if os.path.exists(f"{out}/{name}"):
            os.remove(f"{out}/{name}")
    p = subprocess.run([renode, "--console", "--disable-xwt", "--plain", "-e", f"include @{script}"],
                       cwd=os.path.dirname(os.path.realpath(renode)), stdin=subprocess.DEVNULL,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=600)
    with open(f"{out}/console.txt", "w") as f:
        f.write(p.stdout)
    if not os.path.exists(f"{out}/clean2.raw"):
        sys.exit(p.stdout[-3000:] + "\nRenode did not run the scenario")
    ok = analyse(out, p.stdout)
    print(f"logs: {out}")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
