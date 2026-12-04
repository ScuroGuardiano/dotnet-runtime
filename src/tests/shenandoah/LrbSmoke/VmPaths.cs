// VM paths for the load reference barrier smoke test: runtime code (C++ helpers, FCalls,
// QCalls, stubs, reflection, the exception system, the interop marshalers) that reads object
// references from the heap on behalf of managed code. With the Shenandoah window mode and
// GCShenVerify=1 every such read that misses the barrier sees a poisoned from-space copy.
// Every result printed must be deterministic (no hash codes, no addresses, no timings).

using System;
using System.Collections.Generic;
using System.Linq;
using System.Linq.Expressions;
using System.Reflection;
using System.Reflection.Emit;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;
using System.Threading;

static class VmPaths
{
    // Enough garbage per iteration that the GC runs (and the window opens) in the middle of
    // the VM operations below, in the aggressive modes several times per test.
    static object[] s_garbage = new object[64];
    static int s_garbageIndex;

    static void Churn(int count)
    {
        for (int i = 0; i < count; i++)
        {
            s_garbage[s_garbageIndex++ & 63] = new byte[256 + (i & 127)];
        }
    }

    public static long Run()
    {
        long sum = 0;
        sum += Reflection();
        sum += Exceptions();
        sum += SyncBlocks();
        sum += Emit();
        sum += Expressions();
        sum += Regexes();
        sum += Marshaling();
        sum += Handles();
        sum += Finalizers();
        sum += Json();
        sum += Dynamic();
        sum += ThreadStatics();
        sum += TypeSystem();
        sum += Strings();
        return sum;
    }

    // ------------------------------------------------------------------------------------
    public sealed class Bag
    {
        public string Name = "";
        public object? Payload;
        public Bag? Next;
        public int Value;
        public string Prop { get; set; } = "";
        public Bag() { }
        public Bag(string name, int value) { Name = name; Value = value; }
        public string Describe(string prefix, Bag? other) => prefix + Name + ":" + (other?.Name ?? "-");
        public static string Join(object a, object b) => a.ToString() + "/" + b.ToString();
        public override string ToString() => Name;
    }

    static long Reflection()
    {
        long sum = 0;
        Type t = typeof(Bag);
        FieldInfo name = t.GetField(nameof(Bag.Name))!;
        FieldInfo payload = t.GetField(nameof(Bag.Payload))!;
        FieldInfo next = t.GetField(nameof(Bag.Next))!;
        PropertyInfo prop = t.GetProperty(nameof(Bag.Prop))!;
        MethodInfo describe = t.GetMethod(nameof(Bag.Describe))!;
        MethodInfo join = t.GetMethod(nameof(Bag.Join))!;
        ConstructorInfo ctor = t.GetConstructor(new[] { typeof(string), typeof(int) })!;

        Bag? prev = null;
        for (int i = 0; i < 2000; i++)
        {
            var b = (Bag)ctor.Invoke(new object[] { "r" + i, i });
            name.SetValue(b, "n" + i);
            payload.SetValue(b, new int[] { i, i + 1 });
            next.SetValue(b, prev);
            prop.SetValue(b, "p" + (i % 10));
            Churn(4);
            sum += ((string)name.GetValue(b)!).Length;
            sum += ((int[])payload.GetValue(b)!)[1];
            sum += ((string)prop.GetValue(b)!).Length;
            sum += ((string)describe.Invoke(b, new object?[] { "x", prev })!).Length;
            sum += ((string)join.Invoke(null, new object[] { b, i })!).Length;
            var c = (Bag)Activator.CreateInstance(typeof(Bag), "a" + i, i)!;
            sum += c.Value + (next.GetValue(b) == prev ? 1 : 0);
            prev = b;
            if ((i & 255) == 0)
            {
                prev = null;
            }
        }
        return sum;
    }

    // ------------------------------------------------------------------------------------
    sealed class CustomException : Exception
    {
        public readonly Bag Bag;
        public CustomException(string message, Bag bag, Exception? inner) : base(message, inner) { Bag = bag; }
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    static void Thrower(int depth, Bag bag)
    {
        Churn(2);
        if (depth == 0)
        {
            throw new CustomException("deep " + bag.Name, bag, new InvalidOperationException("inner " + bag.Value));
        }
        try
        {
            Thrower(depth - 1, bag);
        }
        finally
        {
            Churn(2);
        }
    }

    static long Exceptions()
    {
        long sum = 0;
        for (int i = 0; i < 400; i++)
        {
            var bag = new Bag("e" + i, i);
            try
            {
                try
                {
                    Thrower(i % 6, bag);
                }
                catch (CustomException e) when (e.Bag.Value % 3 == 0)
                {
                    Churn(4);
                    throw new AggregateException("agg", e);
                }
                catch (CustomException e)
                {
                    e.Data["key"] = bag;
                    throw;
                }
            }
            catch (AggregateException e)
            {
                var inner = (CustomException)e.InnerExceptions[0];
                sum += inner.Message.Length + inner.InnerException!.Message.Length + inner.Bag.Value;
                sum += (inner.StackTrace != null) ? 1 : 0;
            }
            catch (CustomException e)
            {
                sum += e.Message.Length + ((Bag)e.Data["key"]!).Value;
                sum += e.ToString().Contains("deep e") ? 1 : 0;
            }

            // Exceptions raised by the runtime itself.
            object o = i % 2 == 0 ? "str" : bag;
            try
            {
                sum += ((Bag)o).Value;
            }
            catch (InvalidCastException e)
            {
                sum += e.Message.Length > 0 ? 1 : 0;
            }
            int[]? arr = i % 3 == 0 ? null : new int[2];
            try
            {
                sum += arr![i % 4];
            }
            catch (NullReferenceException)
            {
                sum += 3;
            }
            catch (IndexOutOfRangeException)
            {
                sum += 5;
            }
        }
        return sum;
    }

    // ------------------------------------------------------------------------------------
    static long SyncBlocks()
    {
        long sum = 0;
        var objs = new object[512];
        var hashes = new int[objs.Length];
        for (int i = 0; i < objs.Length; i++)
        {
            objs[i] = new Bag("s" + i, i);
            hashes[i] = RuntimeHelpers.GetHashCode(objs[i]);
        }

        // Thin locks inflated to sync blocks by contention and by Wait/Pulse.
        var queue = new Queue<Bag>();
        var gate = new object();
        var consumer = new Thread(() =>
        {
            for (int n = 0; n < 2000; n++)
            {
                lock (gate)
                {
                    while (queue.Count == 0)
                    {
                        Monitor.Wait(gate);
                    }
                    var b = queue.Dequeue();
                    Interlocked.Add(ref sum, b.Value);
                }
            }
        });
        consumer.Start();
        for (int n = 0; n < 2000; n++)
        {
            object o = objs[n % objs.Length];
            lock (o)
            {
                Churn(2);
                lock (gate)
                {
                    queue.Enqueue((Bag)o);
                    Monitor.Pulse(gate);
                }
            }
        }
        consumer.Join();

        for (int i = 0; i < objs.Length; i++)
        {
            Churn(1);
            if (RuntimeHelpers.GetHashCode(objs[i]) != hashes[i])
            {
                Program.Expect(false, "object hash code changed after relocation");
            }
            Monitor.Enter(objs[i]);
            sum += Monitor.IsEntered(objs[i]) ? 1 : 0;
            Monitor.Exit(objs[i]);
        }
        return sum;
    }

    // ------------------------------------------------------------------------------------
    static long Emit()
    {
        // object Get(Bag b) => b.Next.Payload, and void Set(Bag b, object v) => b.Payload = v
        var get = new DynamicMethod("GetNextPayload", typeof(object), new[] { typeof(Bag) }, typeof(VmPaths).Module);
        ILGenerator il = get.GetILGenerator();
        il.Emit(OpCodes.Ldarg_0);
        il.Emit(OpCodes.Ldfld, typeof(Bag).GetField(nameof(Bag.Next))!);
        il.Emit(OpCodes.Ldfld, typeof(Bag).GetField(nameof(Bag.Payload))!);
        il.Emit(OpCodes.Ret);
        var getter = get.CreateDelegate<Func<Bag, object>>();

        var set = new DynamicMethod("SetPayload", null, new[] { typeof(Bag), typeof(object) }, typeof(VmPaths).Module);
        il = set.GetILGenerator();
        il.Emit(OpCodes.Ldarg_0);
        il.Emit(OpCodes.Ldarg_1);
        il.Emit(OpCodes.Stfld, typeof(Bag).GetField(nameof(Bag.Payload))!);
        il.Emit(OpCodes.Ret);
        var setter = set.CreateDelegate<Action<Bag, object>>();

        long sum = 0;
        for (int i = 0; i < 20000; i++)
        {
            var b = new Bag("d" + (i & 15), i) { Next = new Bag("n", i) };
            setter(b.Next, "payload" + (i & 7));
            Churn(1);
            sum += ((string)getter(b)).Length;
        }
        return sum;
    }

    // ------------------------------------------------------------------------------------
    static long Expressions()
    {
        ParameterExpression p = Expression.Parameter(typeof(Bag), "b");
        // b => b.Name + b.Next.Name
        var body = Expression.Call(typeof(string).GetMethod(nameof(string.Concat), new[] { typeof(string), typeof(string) })!,
            Expression.Field(p, nameof(Bag.Name)),
            Expression.Field(Expression.Field(p, nameof(Bag.Next)), nameof(Bag.Name)));
        Func<Bag, string> compiled = Expression.Lambda<Func<Bag, string>>(body, p).Compile();
        Func<Bag, string> interpreted = Expression.Lambda<Func<Bag, string>>(body, p).Compile(preferInterpretation: true);

        long sum = 0;
        var list = new List<Bag>();
        for (int i = 0; i < 3000; i++)
        {
            var b = new Bag("x" + (i % 100), i) { Next = new Bag("y" + (i % 7), i) };
            list.Add(b);
            sum += compiled(b).Length + interpreted(b).Length;
            Churn(1);
        }

        // LINQ with closures and grouping.
        sum += list.Where(b => b.Value % 3 == 0).GroupBy(b => b.Next!.Name).OrderBy(g => g.Key)
            .Select(g => g.Key.Length * g.Count()).Sum();
        return sum;
    }

    // ------------------------------------------------------------------------------------
    static long Regexes()
    {
        var compiled = new Regex(@"(?<word>[a-z]+)(?<num>\d+)", RegexOptions.Compiled);
        var interpreted = new Regex(@"(?<word>[a-z]+)(?<num>\d+)");
        long sum = 0;
        for (int i = 0; i < 2000; i++)
        {
            string input = "abc" + i + " def" + (i * 7) + " gh" + (i % 13);
            foreach (Match m in compiled.Matches(input))
            {
                sum += m.Groups["word"].Value.Length + int.Parse(m.Groups["num"].Value);
            }
            sum += interpreted.Replace(input, "${num}${word}").Length;
            Churn(2);
        }
        return sum;
    }

    // ------------------------------------------------------------------------------------
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Ansi)]
    sealed class NativeRecord
    {
        public int Id;
        [MarshalAs(UnmanagedType.LPStr)] public string? Name;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = 4)] public int[] Values = new int[4];
    }

    [DllImport("libc", EntryPoint = "strlen")]
    static extern nuint StrLen([MarshalAs(UnmanagedType.LPStr)] string s);

    [DllImport("libc", EntryPoint = "memcpy")]
    static extern IntPtr MemCpy(int[] dest, int[] src, nuint count);

    static long Marshaling()
    {
        long sum = 0;
        IntPtr mem = Marshal.AllocHGlobal(Marshal.SizeOf<NativeRecord>());
        try
        {
            for (int i = 0; i < 3000; i++)
            {
                string s = "marshal" + i;
                sum += (long)StrLen(s);
                var src = new int[] { i, i + 1, i + 2, i + 3 };
                var dst = new int[4];
                Churn(1);
                MemCpy(dst, src, 16);
                sum += dst[3];

                var rec = new NativeRecord { Id = i, Name = s };
                rec.Values[2] = i;
                Marshal.StructureToPtr(rec, mem, false);
                Churn(1);
                var back = Marshal.PtrToStructure<NativeRecord>(mem)!;
                sum += back.Id + back.Name!.Length + back.Values[2];
                Marshal.DestroyStructure<NativeRecord>(mem);

                IntPtr str = Marshal.StringToHGlobalUni(s);
                sum += Marshal.PtrToStringUni(str)!.Length;
                Marshal.FreeHGlobal(str);
            }
        }
        finally
        {
            Marshal.FreeHGlobal(mem);
        }
        return sum;
    }

    // ------------------------------------------------------------------------------------
    static long Handles()
    {
        long sum = 0;
        var handles = new List<GCHandle>();
        var keep = new List<Bag>();
        var cwt = new ConditionalWeakTable<Bag, Bag>();
        for (int i = 0; i < 2000; i++)
        {
            var b = new Bag("h" + i, i) { Payload = new string('z', i % 17) };
            keep.Add(b);
            handles.Add(GCHandle.Alloc(b, (i % 3) switch { 0 => GCHandleType.Normal, 1 => GCHandleType.Weak, _ => GCHandleType.WeakTrackResurrection }));
            cwt.Add(b, new Bag("v" + i, i * 2));
            Churn(2);
        }
        for (int i = 0; i < handles.Count; i++)
        {
            GCHandle h = GCHandle.FromIntPtr(GCHandle.ToIntPtr(handles[i]));
            var b = (Bag)h.Target!;
            sum += b.Value + ((string)b.Payload!).Length;
            sum += cwt.TryGetValue(b, out Bag? v) ? v.Value : -1;
            h.Free();
            Churn(1);
        }
        GC.KeepAlive(keep);
        return sum;
    }

    // ------------------------------------------------------------------------------------
    static int s_finalized;
    static Bag? s_resurrected;

    sealed class Finalizable
    {
        readonly Bag _bag;
        readonly bool _resurrect;
        public Finalizable(Bag bag, bool resurrect) { _bag = bag; _resurrect = resurrect; }
        ~Finalizable()
        {
            if (_bag.Name.StartsWith("f"))
            {
                Interlocked.Increment(ref s_finalized);
            }
            if (_resurrect)
            {
                s_resurrected = _bag;
            }
        }
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    static void MakeFinalizable(int count)
    {
        for (int i = 0; i < count; i++)
        {
            _ = new Finalizable(new Bag("f" + i, i), i == count - 1);
            Churn(1);
        }
    }

    static long Finalizers()
    {
        s_finalized = 0;
        MakeFinalizable(500);
        for (int i = 0; i < 3; i++)
        {
            GC.Collect();
            GC.WaitForPendingFinalizers();
        }
        return s_finalized + (s_resurrected?.Value ?? -1);
    }

    // ------------------------------------------------------------------------------------
    public sealed class Doc
    {
        public string Title { get; set; } = "";
        public List<Doc> Children { get; set; } = new();
        public Dictionary<string, int[]> Map { get; set; } = new();
        public object? Extra { get; set; }
    }

    static long Json()
    {
        long sum = 0;
        for (int i = 0; i < 200; i++)
        {
            var root = new Doc { Title = "root" + i };
            for (int j = 0; j < 10; j++)
            {
                root.Children.Add(new Doc { Title = "c" + j, Map = { ["k" + j] = new[] { i, j } } });
            }
            root.Extra = root.Children[i % 10].Title;
            string text = JsonSerializer.Serialize(root);
            Churn(4);
            Doc back = JsonSerializer.Deserialize<Doc>(text)!;
            sum += text.Length + back.Children.Count + back.Children[3].Map["k3"][0];
            using JsonDocument jd = JsonDocument.Parse(text);
            sum += jd.RootElement.GetProperty("Children").GetArrayLength();
        }
        return sum;
    }

    // ------------------------------------------------------------------------------------
    static long Dynamic()
    {
        long sum = 0;
        for (int i = 0; i < 1000; i++)
        {
            dynamic d = (i % 2 == 0) ? new Bag("dyn" + i, i) : (object)("text" + i);
            sum += d.ToString().Length;
            if (i % 2 == 0)
            {
                d.Payload = "p" + i;
                sum += ((string)d.Payload).Length + d.Value;
            }
            Churn(1);
        }
        return sum;
    }

    // ------------------------------------------------------------------------------------
    [ThreadStatic] static Bag? t_bag;
    [ThreadStatic] static string? t_text;
    static readonly ThreadLocal<List<Bag>> s_local = new(() => new List<Bag>());
    static readonly AsyncLocal<Bag?> s_async = new();

    static long ThreadStatics()
    {
        long total = 0;
        var threads = new Thread[4];
        for (int t = 0; t < threads.Length; t++)
        {
            int id = t;
            threads[t] = new Thread(() =>
            {
                long sum = 0;
                for (int i = 0; i < 5000; i++)
                {
                    t_bag = new Bag("t" + id, i) { Next = t_bag };
                    if ((i & 63) == 0)
                    {
                        t_bag.Next = null;
                    }
                    t_text = "text" + (i & 31);
                    s_local.Value!.Add(t_bag);
                    if (s_local.Value.Count > 100)
                    {
                        s_local.Value.Clear();
                    }
                    s_async.Value = t_bag;
                    Churn(1);
                    sum += t_bag.Value + t_text.Length + s_async.Value!.Name.Length + (t_bag.Next?.Value ?? 0);
                }
                Interlocked.Add(ref total, sum);
            });
            threads[t].Start();
        }
        foreach (Thread th in threads)
        {
            th.Join();
        }
        return total;
    }

    // ------------------------------------------------------------------------------------
    enum Color { Red, Green, Blue }
    interface IShape { int Area(); }
    struct Square : IShape { public int Side; public string Tag; public int Area() => Side * Side + Tag.Length; }

    static long TypeSystem()
    {
        long sum = 0;
        for (int i = 0; i < 2000; i++)
        {
            Type gen = typeof(List<>).MakeGenericType(i % 2 == 0 ? typeof(string) : typeof(Bag));
            var list = (System.Collections.IList)Activator.CreateInstance(gen)!;
            list.Add(i % 2 == 0 ? "s" + i : new Bag("b" + i, i));
            sum += list.Count + list[0]!.ToString()!.Length;

            Array arr = Array.CreateInstance(typeof(object), 8);
            arr.SetValue(new Bag("a", i), i % 8);
            sum += ((Bag)arr.GetValue(i % 8)!).Value;

            // Array.Copy with a cast check per element (object[] -> Bag[]).
            var objs = new object[16];
            for (int j = 0; j < objs.Length; j++)
            {
                objs[j] = new Bag("c" + j, j);
            }
            Churn(2);
            var bags = new Bag[16];
            Array.Copy(objs, bags, 16);
            sum += bags[15].Value + bags[7].Name.Length;

            object boxed = new Square { Side = i % 9, Tag = "sq" + (i % 3) };
            sum += ((IShape)boxed).Area();
            sum += boxed.Equals(new Square { Side = i % 9, Tag = "sq" + (i % 3) }) ? 1 : 0;
            int? nullable = (i % 4 == 0) ? null : i;
            object? boxedNullable = nullable;
            sum += boxedNullable is int v ? v : 0;
            sum += Enum.GetName((Color)(i % 3))!.Length + Enum.Parse<Color>("Blue").GetHashCode();
            sum += Type.GetType("VmPaths+Bag") == typeof(Bag) ? 1 : 0;
        }
        return sum;
    }

    // ------------------------------------------------------------------------------------
    static long Strings()
    {
        long sum = 0;
        var sb = new StringBuilder();
        for (int i = 0; i < 5000; i++)
        {
            string s = string.Concat("a", i.ToString(), "b", (i * 3).ToString("X"), "c");
            sum += string.IsInterned(s) != null ? 1 : 0;
            if (i % 100 == 0)
            {
                sum += ReferenceEquals(string.Intern(s), string.Intern(new string(s.AsSpan()))) ? 1 : 0;
            }
            sb.Append(s).Append(',');
            if (sb.Length > 4096)
            {
                sum += sb.ToString().Split(',').Length;
                sb.Clear();
            }
            sum += string.Format("{0}-{1}-{2:F2}", s, i, i / 7.0).Length;
            sum += s.ToUpperInvariant().CompareTo(s) + string.Join("|", new object[] { s, i, 'c' }).Length;
            Churn(1);
        }
        return sum;
    }
}
