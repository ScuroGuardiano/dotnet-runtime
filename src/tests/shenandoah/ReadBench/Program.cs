// Read benchmark: the cost of the load reference barrier on code that mostly reads object
// references from the heap and allocates almost nothing (so the GC rarely runs and the
// barrier almost always takes its fast path).
//
// Usage: ReadBench [seconds per test = 3] [nodes = 4096]
// Output: one line per test with the best time per operation of 5 rounds.

using System;
using System.Collections.Generic;
using System.Diagnostics;

sealed class Node
{
    public Node? Next;
    public Node? Left, Right;
    public int Value;
    public string Name = "";
}

static class Program
{
    static int Count;

    static int Main(string[] args)
    {
        double seconds = args.Length > 0 ? double.Parse(args[0]) : 3;
        Count = args.Length > 1 ? int.Parse(args[1]) : 4096;

        var nodes = new Node[Count];
        var rng = new Random(42);
        for (int i = 0; i < Count; i++)
        {
            nodes[i] = new Node { Value = i, Name = "n" + i };
        }
        // A list in a random order (pointer chasing).
        var order = new int[Count];
        for (int i = 0; i < Count; i++) order[i] = i;
        rng.Shuffle(order);
        for (int i = 0; i + 1 < Count; i++) nodes[order[i]].Next = nodes[order[i + 1]];
        Node head = nodes[order[0]];
        // A balanced binary search tree by Value.
        Node root = Build(nodes, 0, Count - 1)!;
        var dict = new Dictionary<string, Node>();
        foreach (Node n in nodes) dict[n.Name] = n;
        var keys = new string[1024];
        for (int i = 0; i < keys.Length; i++) keys[i] = nodes[rng.Next(Count)].Name;

        long expectedSum = (long)Count * (Count - 1) / 2;
        bool ok = true;

        Measure("array (object[] + field)", seconds, Count, () =>
        {
            long sum = 0;
            Node[] a = nodes;
            for (int i = 0; i < a.Length; i++) sum += a[i].Value;
            return sum;
        }, expectedSum, ref ok);

        Measure("list (pointer chasing)", seconds, Count, () =>
        {
            long sum = 0;
            for (Node? n = head; n != null; n = n.Next) sum += n.Value;
            return sum;
        }, expectedSum, ref ok);

        Measure("tree lookups", seconds, 1024, () =>
        {
            long found = 0;
            for (int i = 0; i < 1024; i++)
            {
                int key = (i * 97) % Count;
                Node? n = root;
                while (n != null && n.Value != key) n = key < n.Value ? n.Left : n.Right;
                if (n != null) found++;
            }
            return found;
        }, 1024, ref ok);

        Measure("dictionary lookups", seconds, keys.Length, () =>
        {
            long found = 0;
            foreach (string k in keys) if (dict.TryGetValue(k, out Node? n) && (object)n.Name == k) found++;
            return found;
        }, keys.Length, ref ok);

        Console.WriteLine(ok ? "all results correct" : "WRONG RESULTS");
        return ok ? 100 : 1;
    }

    static Node? Build(Node[] sorted, int lo, int hi)
    {
        if (lo > hi) return null;
        int mid = (lo + hi) / 2;
        Node n = sorted[mid];
        n.Left = Build(sorted, lo, mid - 1);
        n.Right = Build(sorted, mid + 1, hi);
        return n;
    }

    static void Measure(string name, double seconds, int opsPerCall, Func<long> test, long expected, ref bool ok)
    {
        // Warm up (tiering).
        var sw = Stopwatch.StartNew();
        while (sw.Elapsed.TotalSeconds < 1) if (test() != expected) ok = false;

        double best = double.MaxValue;
        for (int round = 0; round < 5; round++)
        {
            long calls = 0;
            sw.Restart();
            while (sw.Elapsed.TotalSeconds < seconds / 5)
            {
                if (test() != expected) ok = false;
                calls++;
            }
            best = Math.Min(best, sw.Elapsed.TotalNanoseconds / (calls * (double)opsPerCall));
        }
        Console.WriteLine($"{name,-28} {best,8:F3} ns/op");
    }
}
