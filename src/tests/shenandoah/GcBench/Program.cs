// GC benchmark: a large live set that worker threads keep replacing (each replaced chain of
// objects dies, the new one lives until it is replaced in turn), plus short-lived garbage,
// and a probe thread that measures how long the mutator is stopped (GC pauses, allocation
// stalls). Every object carries data derived from its seed, checked when it is read: a
// broken invariant (a lost update, a stale or freed object) fails the run.
//
// Usage: GcBench [live MB = 256] [seconds = 20] [worker threads = 2] [events]
// Output (one line per value): ops/s, allocation rate, the stops seen by the probe and the
// slowest operations of the workers. With "events": also the GC events of the runtime
// provider received by an in-process EventListener.

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Diagnostics.Tracing;
using System.Threading;

// Counts the GC events (keyword GC, level Informational) of the runtime.
sealed class GcEventCounter : EventListener
{
    public int Starts, BackgroundStarts, Ends, HeapStats, Triggered;
    public ulong Gen2Size, Gen2Promoted;
    readonly HashSet<uint> _reasons = new();

    protected override void OnEventSourceCreated(EventSource source)
    {
        if (source.Name == "Microsoft-Windows-DotNETRuntime")
        {
            EnableEvents(source, EventLevel.Informational, (EventKeywords)0x1);
        }
    }

    protected override void OnEventWritten(EventWrittenEventArgs e)
    {
        lock (this)
        {
            switch (e.EventName)
            {
                case "GCStart_V2":
                    Starts++;
                    if (Convert.ToUInt32(Payload(e, "Type")) == 1) BackgroundStarts++;
                    _reasons.Add(Convert.ToUInt32(Payload(e, "Reason")));
                    break;
                case "GCEnd_V1":
                    Ends++;
                    break;
                case "GCHeapStats_V2":
                    HeapStats++;
                    Gen2Size = Convert.ToUInt64(Payload(e, "GenerationSize2"));
                    Gen2Promoted = Convert.ToUInt64(Payload(e, "TotalPromotedSize2"));
                    break;
                case "GCTriggered":
                    Triggered++;
                    break;
            }
        }
    }

    static object? Payload(EventWrittenEventArgs e, string name)
    {
        int i = e.PayloadNames!.IndexOf(name);
        return i >= 0 ? e.Payload![i] : null;
    }

    public string Summary()
    {
        lock (this)
        {
            return $"start {Starts} (background {BackgroundStarts}, reasons {string.Join(",", _reasons)}), end {Ends}, " +
                $"heap stats {HeapStats} (last: gen2 {Gen2Size >> 20} MB, promoted {Gen2Promoted >> 20} MB), triggered {Triggered}";
        }
    }
}

sealed class Node
{
    public Node? Next;
    public byte[] Payload = Array.Empty<byte>();
    public int Seed;
}

static class Program
{
    const int NodesPerChain = 4;
    // A chain: 4 nodes of 40 bytes, payloads of 24 + 16..527 bytes.
    const int AverageChainBytes = NodesPerChain * (40 + 24 + 272);

    static volatile bool s_stop;
    static int s_failures;

    static Node NewChain(int seed)
    {
        Node? head = null;
        for (int i = 0; i < NodesPerChain; i++)
        {
            int s = seed * NodesPerChain + i;
            var payload = new byte[16 + (s & 511)];
            payload[0] = (byte)s;
            payload[^1] = (byte)(s >> 8);
            head = new Node { Next = head, Payload = payload, Seed = s };
        }
        return head!;
    }

    static bool CheckChain(Node? n)
    {
        int count = 0;
        for (; n != null; n = n.Next, count++)
        {
            int s = n.Seed;
            byte[] p = n.Payload;
            if (p.Length != 16 + (s & 511) || p[0] != (byte)s || p[^1] != (byte)(s >> 8))
            {
                return false;
            }
        }
        return count == NodesPerChain;
    }

    static int Main(string[] args)
    {
        int liveMB = args.Length > 0 ? int.Parse(args[0]) : 256;
        int seconds = args.Length > 1 ? int.Parse(args[1]) : 20;
        int threads = args.Length > 2 ? int.Parse(args[2]) : 2;
        using GcEventCounter? events = args.Length > 3 && args[3] == "events" ? new GcEventCounter() : null;

        int slots = (int)((long)liveMB * 1024 * 1024 / AverageChainBytes);
        var table = new Node[slots];
        for (int i = 0; i < slots; i++)
        {
            table[i] = NewChain(i);
        }

        // Probe: the gaps between consecutive reads of the clock (a stopped thread).
        long probeGaps1ms = 0, probeGaps10ms = 0;
        double probeMaxMs = 0, probeTotalMs = 0;
        var probe = new Thread(() =>
        {
            long last = Stopwatch.GetTimestamp();
            while (!s_stop)
            {
                long now = Stopwatch.GetTimestamp();
                double gapMs = (now - last) * 1000.0 / Stopwatch.Frequency;
                if (gapMs >= 1.0)
                {
                    probeGaps1ms++;
                    probeTotalMs += gapMs;
                    if (gapMs >= 10.0) probeGaps10ms++;
                    if (gapMs > probeMaxMs) probeMaxMs = gapMs;
                }
                last = now;
                Thread.SpinWait(20);
            }
        });

        long totalOps = 0;
        // Slowest operations: log2 histogram of the operation durations in microseconds.
        var histogram = new long[32];
        double workerMaxMs = 0;
        object statsLock = new();
        var workers = new Thread[threads];
        for (int t = 0; t < threads; t++)
        {
            int self = t;
            workers[t] = new Thread(() =>
            {
                var local = new long[32];
                double localMax = 0;
                long ops = 0;
                uint state = (uint)(self + 1) * 2654435761u;
                int seed = slots + self;
                long last = Stopwatch.GetTimestamp();
                while (!s_stop)
                {
                    state ^= state << 13; state ^= state >> 17; state ^= state << 5;
                    int slot = (int)(state % (uint)slots);
                    // Read another chain, replace one, and make some short-lived garbage.
                    if (!CheckChain(Volatile.Read(ref table[(int)((state >> 5) % (uint)slots)])))
                    {
                        Interlocked.Increment(ref s_failures);
                    }
                    Volatile.Write(ref table[slot], NewChain(seed));
                    seed += threads;
                    var temp = new object[8];
                    temp[state & 7] = temp;
                    GC.KeepAlive(temp);
                    ops++;

                    long now = Stopwatch.GetTimestamp();
                    double us = (now - last) * 1000000.0 / Stopwatch.Frequency;
                    last = now;
                    int bucket = us < 1 ? 0 : Math.Min(31, (int)Math.Log2(us) + 1);
                    local[bucket]++;
                    if (us / 1000.0 > localMax) localMax = us / 1000.0;
                }
                lock (statsLock)
                {
                    totalOps += ops;
                    for (int i = 0; i < 32; i++) histogram[i] += local[i];
                    workerMaxMs = Math.Max(workerMaxMs, localMax);
                }
            });
        }

        long allocatedBefore = GC.GetTotalAllocatedBytes();
        TimeSpan pauseBefore = GC.GetTotalPauseDuration();
        int gcsBefore = GC.CollectionCount(2);
        var sw = Stopwatch.StartNew();
        probe.Start();
        foreach (var w in workers) w.Start();
        Thread.Sleep(seconds * 1000);
        s_stop = true;
        foreach (var w in workers) w.Join();
        probe.Join();
        double elapsed = sw.Elapsed.TotalSeconds;

        for (int i = 0; i < slots; i++)
        {
            if (!CheckChain(table[i])) s_failures++;
        }

        // The 99.99th percentile of the operation durations (upper bound of its bucket).
        long count = 0;
        foreach (long c in histogram) count += c;
        long target = count - count / 10000, seen = 0;
        double p9999Us = 0;
        for (int i = 0; i < 32; i++)
        {
            seen += histogram[i];
            if (seen >= target) { p9999Us = i == 0 ? 1 : Math.Pow(2, i); break; }
        }

        Console.WriteLine($"live set:            {liveMB} MB in {slots} chains, {threads} workers, {elapsed:F1} s");
        Console.WriteLine($"throughput:          {totalOps / elapsed / 1000:F0} K ops/s, {(GC.GetTotalAllocatedBytes() - allocatedBefore) / elapsed / (1 << 20):F0} MB/s allocated");
        Console.WriteLine($"gcs:                 {GC.CollectionCount(2) - gcsBefore}, pause time (GC): {(GC.GetTotalPauseDuration() - pauseBefore).TotalMilliseconds:F0} ms");
        Console.WriteLine($"probe stops >= 1 ms: {probeGaps1ms} ({probeGaps10ms} >= 10 ms), total {probeTotalMs:F0} ms, max {probeMaxMs:F1} ms");
        Console.WriteLine($"worker operations:   p99.99 <= {p9999Us / 1000:F2} ms, max {workerMaxMs:F1} ms");
        if (events != null)
        {
            // The runtime dispatches its events to the listeners asynchronously.
            Thread.Sleep(2000);
            Console.WriteLine($"gc events:           {events.Summary()}");
        }
        Console.WriteLine($"failures:            {s_failures}");
        return s_failures == 0 ? 100 : 1;
    }
}
