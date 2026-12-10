// Smoke test for the load reference barrier pipeline (docs/design/features/shenandoah-gc.md).
// Exercises every way an object reference can be loaded from the heap that the JIT handles
// (L1-L4), with frequent GCs, and prints deterministic results. The output must be identical
// on the stock runtime and on the forked runtime with DOTNET_GCForceLoadBarriers=1.

using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Linq;
using System.Runtime.CompilerServices;
using System.Threading;
using System.Threading.Tasks;

static class Program
{
    static int s_failures;

    static void Check(bool condition, string what)
    {
        if (!condition)
        {
            s_failures++;
            Console.WriteLine($"FAIL: {what}");
        }
    }

    static int Main()
    {
        for (int round = 0; round < 3; round++)
        {
            // Several rounds so that tiered compilation (tier0 -> OSR -> tier1) gets involved.
            Run("fields", Fields.Run);
            Run("arrays", Arrays.Run);
            Run("structs", Structs.Run);
            Run("huge-structs", HugeStructs.Run);
            Run("delegates", Delegates.Run);
            Run("interlocked", Atomics.Run);
            Run("statics", Statics.Run);
            Run("weak", Weak.Run);
            Run("collections", Collections.Run);
            Run("async", () => Async.Run().GetAwaiter().GetResult());
            Run("threads", Threads.Run);
            Run("unsafe", UnsafeLoads.Run);
            Run("bulk-copies", BulkCopies.Run);
            Run("cas-contention", CasContention.Run);
            Run("vm", VmPaths.Run);
            Run("memory-pressure", MemoryPressure.Run);
        }

        Console.WriteLine(s_failures == 0 ? "PASS" : $"FAILURES: {s_failures}");
        return s_failures == 0 ? 100 : 1;
    }

    static void Run(string name, Func<long> test)
    {
        long result;
        try
        {
            result = test();
        }
        catch (Exception e)
        {
            s_failures++;
            Console.WriteLine($"FAIL: {name} threw {e}");
            return;
        }

        Console.WriteLine($"{name}: {result}");
    }

    internal static void Expect(bool condition, string what) => Check(condition, what);

    // ------------------------------------------------------------------------------------
    sealed class Node
    {
        public Node? Next;
        public string Name;
        public int Value;
        public object? Payload;
        public Node(string name, int value) { Name = name; Value = value; }
    }

    static class Fields
    {
        public static long Run()
        {
            Node? head = null;
            for (int i = 0; i < 20000; i++)
            {
                head = new Node("n" + i, i) { Next = head, Payload = (i % 3 == 0) ? new int[i % 17] : i.ToString() };
                if ((i & 1023) == 0) GC.Collect();
            }

            long sum = 0;
            for (Node? n = head; n != null; n = n.Next)
            {
                sum += n.Value + n.Name.Length;
                sum += n.Payload switch { int[] a => a.Length, string s => s.Length, _ => 0 };
                // Chains of dependent loads.
                if (n.Next?.Next?.Name is string s2) sum += s2[0];
            }

            // NRE ordering through a loaded reference.
            Node lonely = new Node("x", 1);
            bool threw = false;
            try { sum += lonely.Next!.Value; } catch (NullReferenceException) { threw = true; }
            Expect(threw, "NRE on null field load");
            return sum;
        }
    }

    static class Arrays
    {
        public static long Run()
        {
            object[] objs = new object[4096];
            string[] strs = new string[4096];
            Node[][] jagged = new Node[64][];
            for (int i = 0; i < objs.Length; i++)
            {
                objs[i] = (i % 2 == 0) ? (object)i : new Node("a" + i, i);
                strs[i] = new string((char)('a' + i % 26), i % 40);
            }
            for (int i = 0; i < jagged.Length; i++)
            {
                jagged[i] = new Node[i + 1];
                for (int j = 0; j <= i; j++) jagged[i][j] = new Node("j", i * j);
            }

            GC.Collect();

            long sum = 0;
            foreach (object o in objs) sum += o is Node n ? n.Value : (int)o;
            foreach (string s in strs) sum += s.Length;
            for (int i = 0; i < jagged.Length; i++)
                for (int j = 0; j < jagged[i].Length; j++)
                    sum += jagged[i][j].Value;

            // Covariant array store and Array.Copy of references.
            object[] covariant = new string[16];
            covariant[3] = "three";
            string[] copy = new string[strs.Length];
            Array.Copy(strs, copy, strs.Length);
            Array.Reverse(copy);
            sum += copy[0].Length + copy[^1].Length + ((string)covariant[3]).Length;

            // Multi-dimensional arrays.
            object[,] md = new object[8, 8];
            for (int i = 0; i < 8; i++) for (int j = 0; j < 8; j++) md[i, j] = $"{i}{j}";
            for (int i = 0; i < 8; i++) sum += ((string)md[i, 7 - i]).Length;
            return sum;
        }
    }

    // Structs containing references: exercised as heap -> local copies, arguments, returns.
    struct Pair { public string A; public object B; }
    struct Big { public string S1; public long L; public object O1; public Node N; public string S2; public int I; }

    sealed class Holder
    {
        public Pair P;
        public Big B;
        public Pair[] Pairs = new Pair[32];
        public Big[] Bigs = new Big[32];
    }

    static class Structs
    {
        [MethodImpl(MethodImplOptions.NoInlining)]
        static long ConsumeBig(Big b) => b.S1.Length + b.L + (b.O1 as string)!.Length + b.N.Value + b.S2.Length + b.I;

        [MethodImpl(MethodImplOptions.NoInlining)]
        static long ConsumePair(Pair p) => p.A.Length + ((Node)p.B).Value;

        [MethodImpl(MethodImplOptions.NoInlining)]
        static Big ReturnBig(Holder h, int i) => h.Bigs[i];

        [MethodImpl(MethodImplOptions.NoInlining)]
        static Pair ReturnPair(Holder h) => h.P;

        [MethodImpl(MethodImplOptions.NoInlining)]
        static void CopyThroughRef(ref Big dst, in Big src) => dst = src;

        public static long Run()
        {
            Holder h = new Holder();
            h.P = new Pair { A = "pair", B = new Node("pb", 7) };
            for (int i = 0; i < h.Bigs.Length; i++)
            {
                h.Bigs[i] = new Big { S1 = "s1-" + i, L = i, O1 = "o" + i, N = new Node("n", i), S2 = "s2", I = -i };
                h.Pairs[i] = new Pair { A = "p" + i, B = new Node("q", i) };
            }
            h.B = h.Bigs[5];

            GC.Collect();

            long sum = 0;
            for (int i = 0; i < h.Bigs.Length; i++)
            {
                Big local = h.Bigs[i];          // heap -> stack copy
                sum += ConsumeBig(local);
                sum += ConsumeBig(h.Bigs[i]);   // heap -> outgoing argument
                sum += ConsumePair(h.Pairs[i]); // register-passed struct
                Big r = ReturnBig(h, i);        // return buffer
                sum += r.N.Value;
                Big viaRef = default;
                CopyThroughRef(ref viaRef, in h.Bigs[i]);
                sum += viaRef.S1.Length;
                h.Bigs[(i + 1) % h.Bigs.Length].O1 = local.O1; // heap -> heap via local
                if ((i & 7) == 0) GC.Collect();
            }

            Pair p = ReturnPair(h);
            sum += p.A.Length + ((Node)p.B).Value + h.B.N.Value;

            // Struct copy heap -> heap.
            h.Pairs[0] = h.Pairs[31];
            h.Bigs[0] = h.Bigs[31];
            sum += h.Pairs[0].A.Length + h.Bigs[0].N.Value;

            // Tuples / KeyValuePairs (generic structs with references).
            var dict = new Dictionary<string, (string, object)>();
            for (int i = 0; i < 100; i++) dict["k" + i] = ("v" + i, new Node("t", i));
            foreach (KeyValuePair<string, (string, object)> kv in dict) sum += kv.Key.Length + kv.Value.Item1.Length + ((Node)kv.Value.Item2).Value;
            return sum;
        }
    }

    // A struct larger than the largest unroll threshold of a block copy (256 bytes with
    // AVX-512) with fewer references than the bulk write barrier takes over at (4): a heap ->
    // stack copy of it is a CpObj, the copy to the temp that the load reference barriers
    // are then applied to (found in MsQuicConfiguration.CacheKey.Equals(object)).
    struct Huge
    {
        public string S;
        public Node N;
        public object O;
        public long L0;
        public long L1;
        public long L2;
        public long L3;
        public long L4;
        public long L5;
        public long L6;
        public long L7;
        public long L8;
        public long L9;
        public long L10;
        public long L11;
        public long L12;
        public long L13;
        public long L14;
        public long L15;
        public long L16;
        public long L17;
        public long L18;
        public long L19;
        public long L20;
        public long L21;
        public long L22;
        public long L23;
        public long L24;
        public long L25;
        public long L26;
        public long L27;
        public long L28;
        public long L29;
        public long L30;
        public long L31;
        public long L32;
        public long L33;
        public long L34;
        public long L35;
        public long L36;

        public static Huge Create(int seed) => new Huge
        {
            S = "huge-" + seed,
            N = new Node("hn", seed),
            O = "o" + seed,
            L0 = seed * 100 + 0,
            L1 = seed * 100 + 1,
            L2 = seed * 100 + 2,
            L3 = seed * 100 + 3,
            L4 = seed * 100 + 4,
            L5 = seed * 100 + 5,
            L6 = seed * 100 + 6,
            L7 = seed * 100 + 7,
            L8 = seed * 100 + 8,
            L9 = seed * 100 + 9,
            L10 = seed * 100 + 10,
            L11 = seed * 100 + 11,
            L12 = seed * 100 + 12,
            L13 = seed * 100 + 13,
            L14 = seed * 100 + 14,
            L15 = seed * 100 + 15,
            L16 = seed * 100 + 16,
            L17 = seed * 100 + 17,
            L18 = seed * 100 + 18,
            L19 = seed * 100 + 19,
            L20 = seed * 100 + 20,
            L21 = seed * 100 + 21,
            L22 = seed * 100 + 22,
            L23 = seed * 100 + 23,
            L24 = seed * 100 + 24,
            L25 = seed * 100 + 25,
            L26 = seed * 100 + 26,
            L27 = seed * 100 + 27,
            L28 = seed * 100 + 28,
            L29 = seed * 100 + 29,
            L30 = seed * 100 + 30,
            L31 = seed * 100 + 31,
            L32 = seed * 100 + 32,
            L33 = seed * 100 + 33,
            L34 = seed * 100 + 34,
            L35 = seed * 100 + 35,
            L36 = seed * 100 + 36,
        };

        [MethodImpl(MethodImplOptions.NoInlining)]
        public static long Sum(Huge h) => h.S.Length + h.N.Value + ((string)h.O).Length + h.L0 + h.L1 + h.L2 + h.L3 + h.L4 + h.L5 + h.L6 + h.L7 + h.L8 + h.L9 + h.L10 + h.L11 + h.L12 + h.L13 + h.L14 + h.L15 + h.L16 + h.L17 + h.L18 + h.L19 + h.L20 + h.L21 + h.L22 + h.L23 + h.L24 + h.L25 + h.L26 + h.L27 + h.L28 + h.L29 + h.L30 + h.L31 + h.L32 + h.L33 + h.L34 + h.L35 + h.L36;
    }

    sealed class HugeHolder
    {
        public Huge H;
        public Huge[] Array = new Huge[4];
    }

    static class HugeStructs
    {
        [MethodImpl(MethodImplOptions.NoInlining)]
        static long Unbox(object o) => o is Huge h ? Huge.Sum(h) : -1;

        [MethodImpl(MethodImplOptions.NoInlining)]
        static Huge FromField(HugeHolder holder) => holder.H;

        [MethodImpl(MethodImplOptions.NoInlining)]
        static long FromArray(HugeHolder holder, int i)
        {
            Huge local = holder.Array[i];
            GC.KeepAlive(holder);
            return Huge.Sum(local);
        }

        public static long Run()
        {
            var holder = new HugeHolder { H = Huge.Create(1) };
            for (int i = 0; i < holder.Array.Length; i++) holder.Array[i] = Huge.Create(10 + i);
            object boxed = Huge.Create(100);
            GC.Collect();

            long sum = 0;
            for (int round = 0; round < 64; round++)
            {
                sum += Unbox(boxed);
                Huge copy = FromField(holder);
                sum += Huge.Sum(copy);
                sum += FromArray(holder, round & 3);
                holder.Array[round & 3] = copy;              // stack -> heap
                holder.H = holder.Array[(round + 1) & 3];    // heap -> heap
                if ((round & 15) == 0) GC.Collect();
            }
            return sum;
        }
    }

    static class Delegates
    {
        sealed class Target
        {
            public int Factor;
            public int Mul(int x) => x * Factor;
        }

        static int s_sideEffects;
        static int SideEffect() { s_sideEffects++; return 1; }

        public static long Run()
        {
            long sum = 0;
            var targets = new List<Func<int, int>>();
            for (int i = 0; i < 200; i++)
            {
                var t = new Target { Factor = i };
                targets.Add(t.Mul);                  // closed instance delegate
                targets.Add(x => x + i);             // closure
                targets.Add(static x => x - 1);      // static lambda
                if ((i & 31) == 0) GC.Collect();
            }
            foreach (Func<int, int> f in targets) sum += f(3);

            Action? multi = null;
            int counter = 0;
            for (int i = 0; i < 10; i++) { int k = i; multi += () => counter += k; }
            GC.Collect();
            multi!();
            sum += counter;

            // Null delegate: the arguments must be evaluated before the NullReferenceException.
            Func<int, int>? nothing = null;
            s_sideEffects = 0;
            bool threw = false;
            try { sum += nothing!(SideEffect()); } catch (NullReferenceException) { threw = true; }
            Expect(threw && s_sideEffects == 1, "delegate NRE after argument evaluation");

            // Many arguments (stack-passed) through a delegate.
            Func<long, long, long, long, long, long, long, long, string, object, long> many =
                (a, b, c, d, e, f, g, h, s, o) => a + b + c + d + e + f + g + h + s.Length + ((Target)o).Factor;
            sum += many(1, 2, 3, 4, 5, 6, 7, 8, "nine", new Target { Factor = 10 });
            return sum;
        }
    }

    static class Atomics
    {
        sealed class Box { public object? Slot; public string? Str; }

        public static long Run()
        {
            Box box = new Box();
            object a = new Node("a", 1), b = new Node("b", 2);
            long sum = 0;

            Expect(Interlocked.CompareExchange(ref box.Slot, a, null) == null, "CAS null->a");
            Expect(Interlocked.CompareExchange(ref box.Slot, b, null) == a, "CAS fails, returns a");
            Expect(Interlocked.CompareExchange(ref box.Slot, b, a) == a, "CAS a->b");
            Expect(Interlocked.Exchange(ref box.Slot, null) == b, "XCHG b->null");
            Expect(Interlocked.Exchange(ref box.Slot, a) == null, "XCHG null->a");
            Expect(Interlocked.CompareExchange(ref box.Str, "s", null) == null, "generic CAS");
            Expect(Interlocked.Exchange<string?>(ref box.Str, null) == "s", "generic XCHG to null");

            // Lock-free stack under contention.
            Node? top = null;
            Parallel.For(0, 8, t =>
            {
                for (int i = 0; i < 5000; i++)
                {
                    Node n = new Node("c", 1);
                    Node? old;
                    do { old = Volatile.Read(ref top); n.Next = old; }
                    while (Interlocked.CompareExchange(ref top, n, old) != old);
                }
            });
            for (Node? n = top; n != null; n = n.Next) sum += n.Value;
            Expect(sum == 40000, "lock-free stack count");

            var lazy = new Lazy<string>(() => "lazy" + sum, LazyThreadSafetyMode.PublicationOnly);
            sum += lazy.Value.Length;
            return sum;
        }
    }

    static class Statics
    {
        static string s_str = "static-string";
        static Node s_node = new Node("static", 42);
        [ThreadStatic] static Node? t_node;
        static readonly object s_readonly = new Node("ro", 5);

        public static long Run()
        {
            t_node ??= new Node("tls", 3);
            GC.Collect();
            long sum = s_str.Length + s_node.Value + t_node.Value + ((Node)s_readonly).Value;
            s_node = new Node("static2", 43);
            sum += s_node.Value + "literal".Length + string.Empty.Length;
            return sum;
        }
    }

    static class Weak
    {
        static readonly ConditionalWeakTable<object, string> s_cwt = new();

        public static long Run()
        {
            long sum = 0;
            var keep = new List<object>();
            var weak = new List<WeakReference<object>>();
            for (int i = 0; i < 1000; i++)
            {
                object o = new Node("w", i);
                weak.Add(new WeakReference<object>(o));
                if (i % 2 == 0) keep.Add(o);
                s_cwt.Add(o, "v" + i);
            }
            GC.Collect();
            GC.WaitForPendingFinalizers();
            GC.Collect();
            foreach (var w in weak)
                if (w.TryGetTarget(out object? t)) { sum += ((Node)t).Value % 2 == 0 ? 1 : 0; s_cwt.TryGetValue(t, out _); }
            foreach (object o in keep) sum += s_cwt.TryGetValue(o, out string? v) ? v.Length : -1000;

            var handle = System.Runtime.InteropServices.GCHandle.Alloc(keep[0]);
            GC.Collect();
            sum += ((Node)handle.Target!).Value;
            handle.Free();
            GC.KeepAlive(keep);
            return sum;
        }
    }

    static class Collections
    {
        public static long Run()
        {
            var rnd = new Random(12345);
            var list = Enumerable.Range(0, 20000).Select(i => new Node("x" + rnd.Next(1000), i)).ToList();
            var groups = list.GroupBy(n => n.Name).OrderBy(g => g.Key, StringComparer.Ordinal).Take(50).ToList();
            long sum = groups.Sum(g => (long)g.Count() + g.Key.Length);
            var dict = list.ToDictionary(n => n.Value, n => n.Name);
            sum += dict.Values.Sum(s => s.Length);
            var set = new HashSet<string>(list.Select(n => n.Name));
            sum += set.Count;
            var sorted = list.Select(n => n.Name).ToArray();
            Array.Sort(sorted, StringComparer.Ordinal);
            sum += sorted[0].Length + sorted[^1].Length;
            var cq = new ConcurrentDictionary<string, List<int>>();
            Parallel.ForEach(list, n => cq.AddOrUpdate(n.Name, _ => new List<int> { 1 }, (_, l) => { lock (l) l.Add(1); return l; }));
            sum += cq.Values.Sum(l => l.Count);
            sum += string.Join(",", list.Take(100).Select(n => n.Name)).Length;
            return sum;
        }
    }

    static class Async
    {
        static async Task<string> Leaf(int i)
        {
            await Task.Yield();
            return "leaf" + i;
        }

        public static async Task<long> Run()
        {
            long sum = 0;
            var tasks = Enumerable.Range(0, 200).Select(Leaf).ToArray();
            foreach (string s in await Task.WhenAll(tasks)) sum += s.Length;
            for (int i = 0; i < 50; i++)
            {
                sum += (await Leaf(i)).Length;
                if (i % 10 == 0) GC.Collect();
            }
            return sum;
        }
    }

    static class Threads
    {
        public static long Run()
        {
            long total = 0;
            var shared = new Node[256];
            for (int i = 0; i < shared.Length; i++) shared[i] = new Node("t", i);
            var threads = new Thread[4];
            long[] results = new long[threads.Length];
            for (int t = 0; t < threads.Length; t++)
            {
                int id = t;
                threads[t] = new Thread(() =>
                {
                    long local = 0;
                    for (int iter = 0; iter < 2000; iter++)
                    {
                        Node n = shared[(iter * 7 + id) % shared.Length];
                        local += n.Value + n.Name.Length;
                        // Allocation pressure: GCs happen while other threads load references.
                        var garbage = new object[16];
                        garbage[iter % 16] = n;
                        local += garbage.Count(o => o != null);
                    }
                    results[id] = local;
                });
                threads[t].Start();
            }
            foreach (Thread th in threads) th.Join();
            foreach (long r in results) total += r;
            return total;
        }
    }


    // Untyped GC-safe bulk copies from the heap to the stack (the VM's bulk copy barrier):
    // Span<T>.CopyTo, Array.Copy-like paths, Nullable<T> unboxing, List<T>.CopyTo.
    [InlineArray(8)]
    struct EightPairs { CopyPair _e0; }

    [InlineArray(3)]
    struct ThreeObjects { object? _e0; }

    struct CopyPair
    {
        public string Name;
        public long Number;
        public Node? Node;
    }

    static class BulkCopies
    {
        public static long Run()
        {
            long sum = 0;
            var heapPairs = new CopyPair[8];
            for (int i = 0; i < heapPairs.Length; i++)
                heapPairs[i] = new CopyPair { Name = "p" + i, Number = i, Node = new Node("n" + i, i * 10) };

            // Heap array -> stack inline array.
            EightPairs onStack = default;
            heapPairs.AsSpan().CopyTo(onStack);
            GC.Collect();
            foreach (ref readonly CopyPair p in (ReadOnlySpan<CopyPair>)onStack)
                sum += p.Name.Length + p.Number + p.Node!.Value;

            // Heap array of references -> stackalloc'd span of references (via InlineArray).
            var objs = new object?[] { "abc", new Node("x", 7), "de" };
            ThreeObjects stackObjsStorage = default;
            Span<object?> stackObjs = stackObjsStorage;
            objs.AsSpan().CopyTo(stackObjs);
            GC.Collect();
            sum += ((string)stackObjs[0]!).Length + ((Node)stackObjs[1]!).Value + ((string)stackObjs[2]!).Length;

            // List<T>.CopyTo into a stack span; overlapping copy within the heap.
            var list = new List<CopyPair>(heapPairs);
            EightPairs fromList = default;
            list.CopyTo(fromList);
            sum += fromList[7].Node!.Value;
            Array.Copy(heapPairs, 0, heapPairs, 1, 7);
            sum += heapPairs[1].Name.Length + heapPairs[7].Node!.Value;

            // Nullable<T> unboxing of a struct with references, to the stack.
            object boxed = new CopyPair { Name = "boxed", Number = 3, Node = new Node("b", 4) };
            CopyPair? unboxed = (CopyPair?)boxed;
            GC.Collect();
            sum += unboxed!.Value.Name.Length + unboxed.Value.Number + unboxed.Value.Node!.Value;
            object boxedKv = new KeyValuePair<string, object>("k", "v");
            var kv = (KeyValuePair<string, object>?)boxedKv;
            sum += kv!.Value.Key.Length + ((string)kv.Value.Value).Length;
            return sum;
        }
    }

    // Interlocked.CompareExchange on references under contention, with GCs in between:
    // exercises the VM's CAS barrier loop with mixed success and failure.
    static class CasContention
    {
        sealed class Cell { public object? Value; }

        public static long Run()
        {
            var cells = new Cell[16];
            for (int i = 0; i < cells.Length; i++) cells[i] = new Cell { Value = new Node("c", 0) };
            long successes = 0;
            var threads = new Thread[4];
            for (int t = 0; t < threads.Length; t++)
            {
                threads[t] = new Thread(() =>
                {
                    long local = 0;
                    for (int i = 0; i < 20000; i++)
                    {
                        Cell cell = cells[i % cells.Length];
                        object? seen = Volatile.Read(ref cell.Value);
                        var next = new Node("c", ((Node)seen!).Value + 1);
                        if (Interlocked.CompareExchange(ref cell.Value, next, seen) == seen) local++;
                        if ((i & 1023) == 0) GC.Collect(0);
                    }
                    Interlocked.Add(ref successes, local);
                });
                threads[t].Start();
            }
            foreach (Thread th in threads) th.Join();

            long total = 0;
            foreach (Cell c in cells) total += ((Node)c.Value!).Value;
            // Every successful CAS increments exactly one counter by one.
            Expect(total == successes, "CAS successes match counter increments");
            Expect(successes > 0, "some CAS succeeded");
            return 1;
        }
    }

    static unsafe class UnsafeLoads
    {
        public static long Run()
        {
            // References loaded through native pointers (GCHandle-like) and Unsafe.
            object o = new Node("u", 9);
            object[] arr = { o, "s" };
            long sum = 0;
            ref object r0 = ref arr[0];
            sum += ((Node)r0).Value;
            sum += ((Node)Unsafe.Add(ref r0, 0)).Value;
            sum += Unsafe.As<object, Node>(ref arr[0]).Value;
            var span = arr.AsSpan();
            foreach (object x in span) sum += x is Node n ? n.Value : ((string)x).Length;
            GC.Collect();
            sum += ((string)span[1]).Length;
            return sum;
        }
    }
}
