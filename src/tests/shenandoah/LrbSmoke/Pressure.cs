// Memory pressure for the concurrent GC: a large live set (~30 MB) that four threads keep
// replacing while they read each other's objects, with heap to heap copies of references
// (MemberwiseClone, Array.Copy). Run with a small DOTNET_GCHeapHardLimit, allocations fail
// while a cycle runs and the cycle has to finish in a pause (degenerated cycle). Every object
// carries data derived from its seed: a lost update, a stale (from-space) reference or a
// freed live object shows up as a broken invariant.

using System;
using System.Threading;

static class MemoryPressure
{
    sealed class Blob
    {
        public int Seed;
        public byte[] Data = Array.Empty<byte>();
        public Blob? Link;          // a clone of another thread's blob (Link == null)
        public object?[] Refs = new object?[8];

        public Blob CloneShallow() => (Blob)MemberwiseClone();
    }

    const int Slots = 8192;
    const int ThreadCount = 4;
    const int Iterations = 20000;

    static readonly string[] s_names = CreateNames();

    static string[] CreateNames()
    {
        var names = new string[64];
        for (int i = 0; i < names.Length; i++) names[i] = "r" + i;
        return names;
    }

    static int DataLength(int seed) => 1024 + (seed & 4095);

    static Blob Create(int seed, Blob? old, Blob? other)
    {
        var blob = new Blob { Seed = seed, Data = new byte[DataLength(seed)] };
        byte[] data = blob.Data;
        for (int k = 0; k < data.Length; k++) data[k] = (byte)(seed + k);
        if (old != null)
        {
            // Heap to heap copy of references into the new object.
            Array.Copy(old.Refs, blob.Refs, blob.Refs.Length);
        }
        blob.Refs[seed & 7] = s_names[(seed >> 3) & 63];
        if (other != null)
        {
            // Heap to heap copy of a whole object (its Data and Refs references).
            Blob clone = other.CloneShallow();
            clone.Link = null;
            blob.Link = clone;
        }
        return blob;
    }

    static bool Verify(Blob blob, bool allowLink)
    {
        byte[] data = blob.Data;
        if (data.Length != DataLength(blob.Seed)) return false;
        // Sample the data (the full check runs at the end).
        for (int k = 0; k < data.Length; k += 97)
        {
            if (data[k] != (byte)(blob.Seed + k)) return false;
        }
        foreach (object? r in blob.Refs)
        {
            if (r != null && (r is not string s || s[0] != 'r')) return false;
        }
        if (blob.Link != null)
        {
            if (!allowLink || blob.Link.Link != null || !Verify(blob.Link, false)) return false;
        }
        return true;
    }

    static bool VerifyFull(Blob blob)
    {
        if (!Verify(blob, true)) return false;
        byte[] data = blob.Data;
        for (int k = 0; k < data.Length; k++)
        {
            if (data[k] != (byte)(blob.Seed + k)) return false;
        }
        return true;
    }

    public static long Run()
    {
        var table = new Blob?[Slots];
        int failures = 0;
        var threads = new Thread[ThreadCount];
        for (int t = 0; t < ThreadCount; t++)
        {
            int self = t;
            threads[t] = new Thread(() =>
            {
                uint state = (uint)(self + 1) * 2654435761u;
                for (int i = 0; i < Iterations; i++)
                {
                    state ^= state << 13; state ^= state >> 17; state ^= state << 5;
                    // Each thread replaces only its own slots and reads everybody's.
                    int slot = (int)(state % (Slots / ThreadCount)) * ThreadCount + self;
                    int otherSlot = (int)((state >> 7) % Slots);
                    Blob? old = Volatile.Read(ref table[slot]);
                    Blob? other = Volatile.Read(ref table[otherSlot]);
                    if (other != null && !Verify(other, true))
                    {
                        Interlocked.Increment(ref failures);
                    }
                    Volatile.Write(ref table[slot], Create(i * ThreadCount + self, old, other));
                }
            });
            threads[t].Start();
        }
        foreach (Thread th in threads) th.Join();

        GC.Collect();
        long verified = 0;
        foreach (Blob? blob in table)
        {
            if (blob == null) continue;
            if (VerifyFull(blob)) verified++;
            else failures++;
        }
        Program.Expect(failures == 0, $"memory pressure: {failures} broken objects");
        // Deterministic: the number of slots each thread wrote at least once is not, so
        // report only whether every object is intact.
        return failures == 0 ? 1 : 0;
    }
}
