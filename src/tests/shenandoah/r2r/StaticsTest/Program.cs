using System;
using System.Runtime.CompilerServices;
using ShenR2R;

// Compiled with crossgen2 --load-reference-barriers (see run-r2r-statics.sh): Increment uses the
// address of Statics.S.Count from the ReadyToRun helper of a static field outside the version
// bubble, while the GC runs (continuously, concurrently). A write through the address of a stale
// copy of the box (from-space) is lost when the GC moves the box, so the count comes out short.
const int Iterations = 20_000_000;
var keep = new object[1024];

// Garbage first: the box of the static is allocated among it, in a region the GC evacuates.
for (int i = 0; i < 100_000; i++)
{
    keep[i & 1023] = new byte[64];
}
Statics.S.Obj = new object();

nint address = Address();
int moves = 0;
for (int i = 0; i < Iterations; i++)
{
    Increment();
    // Garbage, and some live data to copy (the GC cycles run while Increment runs).
    keep[i & 1023] = new byte[64];
    if ((i & 1023) == 0 && Address() != address)
    {
        address = Address();
        moves++;
    }
}

long count = Read();
Console.WriteLine($"count {count}, expected {Iterations}, the box moved {moves} times");
GC.KeepAlive(keep);
return count == Iterations && Statics.S.Obj is not null ? 100 : 1;

partial class Program
{
    [MethodImpl(MethodImplOptions.NoInlining)]
    static void Increment() => Statics.S.Count++;

    [MethodImpl(MethodImplOptions.NoInlining)]
    static long Read() => Statics.S.Count;

    [MethodImpl(MethodImplOptions.NoInlining)]
    static unsafe nint Address() => (nint)Unsafe.AsPointer(ref Statics.S.Count);
}
