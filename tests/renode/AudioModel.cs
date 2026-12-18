//
// Renode models of the parts the firmware uses in TIM6, TIM7 and DAC1: an update
// event raises both DMA requests, and the DAC records what it converts.
//
using System;
using System.Collections.Generic;
using System.IO;
using Antmicro.Renode.Core;
using Antmicro.Renode.Core.Structure;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Network;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.Network;
using Antmicro.Renode.Peripherals.Timers;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    public class SampleTimer : IDoubleWordPeripheral, IWordPeripheral, IKnownSize
    {
        public SampleTimer(IMachine machine, ulong frequency)
        {
            UpdateRequest = new GPIO();
            Trigger = new GPIO();
            timer = new LimitTimer(machine.ClockSource, frequency, this, "sample", frequency / 48000,
                direction: Direction.Ascending, workMode: WorkMode.Periodic, eventEnabled: true);
            timer.LimitReached += OnUpdate;
        }

        private void OnUpdate()
        {
            // ARPE: the preloaded period applies from this update on
            timer.Limit = arr + 1;
            Updates++;
            PeriodSum += arr + 1;
            Trigger.Set(true); Trigger.Set(false);
            if((dier & 0x100) != 0)
            {
                UpdateRequest.Set(true); UpdateRequest.Set(false);
            }
        }

        public uint ReadDoubleWord(long offset)
        {
            switch(offset)
            {
            case 0x00: return cr1;
            case 0x0C: return dier;
            case 0x24: return (uint)timer.Value;
            case 0x2C: return arr;
            default: return 0;
            }
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            switch(offset)
            {
            case 0x00: cr1 = value; timer.Enabled = (value & 1) != 0; break;
            case 0x0C: dier = value; break;
            case 0x2C: arr = value & 0xFFFF; break;
            }
        }

        public ushort ReadWord(long offset) { return (ushort)ReadDoubleWord(offset); }
        public void WriteWord(long offset, ushort value) { WriteDoubleWord(offset, value); }

        public void Reset() { timer.Reset(); cr1 = 0; dier = 0; arr = 0xFFFF; }

        public long Size => 0x400;
        public GPIO UpdateRequest { get; }
        public GPIO Trigger { get; }
        public ulong Updates { get; private set; }
        public ulong PeriodSum { get; private set; }

        private readonly LimitTimer timer;
        private uint cr1, dier, arr = 0xFFFF;
    }

    public class RecordingDac : IDoubleWordPeripheral, IWordPeripheral, IKnownSize, IGPIOReceiver
    {
        public RecordingDac(IMachine machine) { DmaRequest1 = new GPIO(); DmaRequest2 = new GPIO(); }

        // TIM6 (0) and TIM7 (1) TRGO: convert the holding register, then ask for the next one
        public void OnGPIO(int n, bool value)
        {
            var control = cr >> (16 * n);
            if(!value || (control & 1) == 0)
            {
                return;
            }
            output[n]?.Write(dhr[n]);
            if((control & 0x1000) != 0)
            {
                var request = n == 0 ? DmaRequest1 : DmaRequest2;
                request.Set(true); request.Set(false);
            }
        }

        public void Record(int channel, string path) { output[channel - 1] = new BinaryWriter(File.Create(path)); }
        public void StopRecording() { for(var i = 0; i < 2; i++) { output[i]?.Dispose(); output[i] = null; } }

        public uint ReadDoubleWord(long offset) { return offset == 0 ? cr : 0; }
        public void WriteDoubleWord(long offset, uint value)
        {
            if(offset == 0x00) { cr = value; }
            if(offset == 0x0C) { dhr[0] = (ushort)(value & 0xFFF0); }
            if(offset == 0x18) { dhr[1] = (ushort)(value & 0xFFF0); }
        }
        public ushort ReadWord(long offset) { return (ushort)ReadDoubleWord(offset); }
        public void WriteWord(long offset, ushort value) { WriteDoubleWord(offset, value); }
        public void Reset() { cr = 0; dhr[0] = dhr[1] = 0; }

        public long Size => 0x400;
        public GPIO DmaRequest1 { get; }
        public GPIO DmaRequest2 { get; }

        private readonly BinaryWriter[] output = new BinaryWriter[2];
        private readonly ushort[] dhr = new ushort[2];
        private uint cr;
    }

    // DMA1 with what the stock model lacks: circular mode, half-transfer flag.
    // 16-bit memory-to-peripheral streams only.
    public class CircularDma : IDoubleWordPeripheral, IKnownSize, INumberedGPIOOutput, IGPIOReceiver
    {
        public CircularDma(IMachine machine)
        {
            this.machine = machine;
            var c = new Dictionary<int, IGPIO>();
            for(var i = 0; i < 8; i++) { c[i] = new GPIO(); }
            Connections = c;
        }

        public void OnGPIO(int n, bool value)
        {
            if(!value || (cr[n] & 1) == 0)
            {
                return;
            }
            var item = machine.SystemBus.ReadWord(m0ar[n] + 2 * (reload[n] - ndtr[n]));
            machine.SystemBus.WriteWord(par[n], item);
            ndtr[n]--;
            if(ndtr[n] == reload[n] / 2) { Raise(n, 1u << 4, 1u << 3); }
            if(ndtr[n] == 0)
            {
                ndtr[n] = reload[n];
                if((cr[n] & 0x100) == 0) { cr[n] &= ~1u; }
                Raise(n, 1u << 5, 1u << 4);
            }
        }

        private void Raise(int n, uint flag, uint enable)
        {
            flags[n] |= flag;
            if((cr[n] & enable) != 0) { Connections[n].Set(true); }
        }

        public uint ReadDoubleWord(long offset)
        {
            if(offset < 8)
            {
                uint v = 0;
                for(var i = 0; i < 4; i++) { v |= flags[i + (int)offset] << Shift[i]; }
                return v;
            }
            if(offset < 0x10) { return 0; }
            var n = (int)(offset - 0x10) / 0x18;
            switch((offset - 0x10) % 0x18)
            {
            case 0x00: return cr[n];
            case 0x04: return ndtr[n];
            case 0x08: return par[n];
            case 0x0C: return m0ar[n];
            default: return 0;
            }
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            if(offset < 0x10)
            {
                for(var i = 0; i < 4 && offset >= 8; i++)
                {
                    var s = i + (int)offset - 8;
                    flags[s] &= ~((value >> Shift[i]) & 0x3D);
                    if((flags[s] & 0x30) == 0) { Connections[s].Set(false); }
                }
                return;
            }
            var n = (int)(offset - 0x10) / 0x18;
            switch((offset - 0x10) % 0x18)
            {
            case 0x00: cr[n] = value; break;
            case 0x04: ndtr[n] = reload[n] = value; break;
            case 0x08: par[n] = value; break;
            case 0x0C: m0ar[n] = value; break;
            }
        }

        public void Reset() { Array.Clear(cr, 0, 8); Array.Clear(flags, 0, 8); }
        public long Size => 0x400;
        public IReadOnlyDictionary<int, IGPIO> Connections { get; }

        private static readonly int[] Shift = { 0, 6, 16, 22 };
        private readonly IMachine machine;
        private readonly uint[] cr = new uint[8], ndtr = new uint[8], reload = new uint[8];
        private readonly uint[] par = new uint[8], m0ar = new uint[8], flags = new uint[8];
    }

    // RTP L16 sender with its own clock, plus a log of what the firmware sends.
    public class RtpSender : IMACInterface, IDoubleWordPeripheral, IKnownSize
    {
        // Sender n plays n kHz
        public RtpSender(IMachine machine, int index)
        {
            this.index = index;
            ssrc = (uint)(index << 16);
            MAC = MACAddress.Parse("02:00:00:00:00:0" + index);
            timer = new LimitTimer(machine.ClockSource, 1000000000, this, "rtp", 250000,
                direction: Direction.Ascending, workMode: WorkMode.Periodic, eventEnabled: true);
            timer.LimitReached += SendPacket;
            this.machine = machine;
        }

        // Samples per packet, sender clock offset in ppm, one packet dropped out of N (0: none)
        public void Start(string destinationMac, string destinationIp, int port, int samples, int ppm, int dropEvery)
        {
            dstMac = MACAddress.Parse(destinationMac).Bytes;
            dstIp = System.Net.IPAddress.Parse(destinationIp).GetAddressBytes();
            this.port = port;
            this.samples = samples;
            this.dropEvery = dropEvery;
            period = samples / 48000.0 * 1e9 / (1.0 + ppm * 1e-6);
            remainder = 0;
            ssrc++;
            timer.Limit = (ulong)period;
            timer.Enabled = true;
        }

        public void Stop() { timer.Enabled = false; }

        // On the bus only to get a name in the monitor
        public uint ReadDoubleWord(long offset) { return 0; }
        public void WriteDoubleWord(long offset, uint value) { }
        public long Size => 0x100;

        private void SendPacket()
        {
            remainder += period - Math.Floor(period);
            var carry = Math.Floor(remainder);
            remainder -= carry;
            timer.Limit = (ulong)(Math.Floor(period) + carry);

            var first = timestamp;
            timestamp += (uint)samples;
            sequence++;
            if(dropEvery != 0 && sequence % dropEvery == 0)
            {
                return;
            }
            var udpLength = 8 + 12 + 2 * samples;
            var f = new byte[14 + 20 + udpLength];
            Array.Copy(dstMac, 0, f, 0, 6);
            Array.Copy(MAC.Bytes, 0, f, 6, 6);
            Put16(f, 12, 0x0800);
            f[14] = 0x45; Put16(f, 16, 20 + udpLength); f[22] = 16; f[23] = 17;
            f[26] = 192; f[27] = 168; f[28] = 1; f[29] = (byte)(9 + index);
            Array.Copy(dstIp, 0, f, 30, 4);
            var sum = 0;
            for(var i = 14; i < 34; i += 2) { sum += (f[i] << 8) | f[i + 1]; }
            while(sum > 0xFFFF) { sum = (sum & 0xFFFF) + (sum >> 16); }
            Put16(f, 24, ~sum & 0xFFFF);
            Put16(f, 34, 40000); Put16(f, 36, port); Put16(f, 38, udpLength); // UDP checksum 0: unused
            f[42] = 0x80; f[43] = 96; Put16(f, 44, sequence);
            Put16(f, 46, (int)(first >> 16)); Put16(f, 48, (int)(first & 0xFFFF));
            Put16(f, 52, (int)ssrc);
            for(var i = 0; i < samples; i++)
            {
                // Exactly 48 samples per period at 1 kHz
                Put16(f, 54 + 2 * i, (short)(30000 * Math.Sin(2 * Math.PI * index * ((first + i) % 48) / 48.0)));
            }
            if(EthernetFrame.TryCreateEthernetFrame(f, true, out var frame))
            {
                Sent++;
                FrameReady?.Invoke(frame);
            }
        }

        private static void Put16(byte[] b, int at, int v) { b[at] = (byte)(v >> 8); b[at + 1] = (byte)v; }

        public void ReceiveFrame(EthernetFrame frame)
        {
            var b = frame.Bytes;
            var kind = "other";
            if(b[12] == 8 && b[13] == 6) { kind = "ARP"; }
            else if(b[12] == 8 && b[13] == 0 && b[23] == 2)
            {
                var o = 14 + 4 * (b[14] & 15);
                kind = string.Format("IGMP type {0:x2} group {1}.{2}.{3}.{4}", b[o], b[o + 4], b[o + 5], b[o + 6], b[o + 7]);
            }
            else if(b[12] == 8 && b[13] == 0 && b[23] == 17) { kind = "UDP to port " + ((b[36] << 8) | b[37]); }
            log.Add(kind);
        }

        public string Received { get { var r = string.Join("; ", log); log.Clear(); return r; } }
        public void Reset() { timer.Reset(); }
        public MACAddress MAC { get; set; }
        public event Action<EthernetFrame> FrameReady;
        public int Sent { get; private set; }

        private readonly int index;
        private readonly IMachine machine;
        private readonly LimitTimer timer;
        private readonly List<string> log = new List<string>();
        private byte[] dstMac, dstIp;
        private int port, samples, dropEvery;
        private double period, remainder;
        private uint timestamp = 0xFFFFF000, ssrc;
        private ushort sequence = 65000;
    }
}
