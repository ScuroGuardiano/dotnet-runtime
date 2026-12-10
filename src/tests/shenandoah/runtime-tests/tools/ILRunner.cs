// ShenILRunner <test assembly>: runs the tests of an IL test assembly that has no entry point.
// In the test tree such an assembly is a library that a merged runner references, and
// XUnitWrapperGenerator (src/tests/Common/XUnitWrapperGenerator) generates the calls of its
// tests at build time. This runner applies the same rules by reflection, for a linux-x64
// CoreCLR build of priority 1:
//   - a test is a public method of a public type with [Fact] or [ConditionalFact] (no
//     parameters) or [Theory]/[ConditionalTheory] with [InlineData], unless the attribute sets Skip;
//   - a static method returning int must return 100; an instance method runs on a new
//     instance (disposed after the call if IDisposable);
//   - the filter attributes of the method and its containing types and assembly:
//     ConditionalFact/ConditionalTheory/ConditionalClass (run if every condition member is true),
//     ActiveIssue (skipped on CoreCLR or Linux or .NET Core, or if every condition member is
//     true), SkipOnPlatform/PlatformSpecific (on Linux), SkipOnTargetFramework (.NET Core),
//     SkipOnCoreClr (the platforms and runtime configurations as TestLibrary detects them),
//     SkipOnMono and OuterLoop (no effect on CoreCLR at priority 1).
// The generated runner stops at the first failing test: so does this one. Exits with 100 when
// every test passed (or was skipped), 101 otherwise.
using System;
using System.Collections.Generic;
using System.Linq;
using System.Reflection;

internal static class ShenILRunner
{
    // TestPlatforms.Linux, TestRuntimes.CoreCLR, TargetFrameworkMonikers.Netcoreapp.
    private const int Linux = 2;
    private const int CoreCLR = 1;
    private const int Netcoreapp = 1;

    private static int Main(string[] args)
    {
        if (args.Length != 1)
        {
            Console.WriteLine("usage: ShenILRunner <test assembly>");
            return 2;
        }
        Assembly assembly = Assembly.LoadFrom(args[0]);
        int run = 0;
        try
        {
            foreach (Type type in assembly.GetTypes())
            {
                if (!IsVisible(type))
                {
                    continue;
                }
                foreach (MethodInfo method in type.GetMethods(BindingFlags.Public | BindingFlags.Static | BindingFlags.Instance | BindingFlags.DeclaredOnly))
                {
                    run += RunTests(method);
                }
            }
        }
        catch (Exception e)
        {
            Console.WriteLine(e is TargetInvocationException { InnerException: Exception inner } ? inner.ToString() : e.ToString());
            return 101;
        }
        if (s_found == 0)
        {
            // Nothing to run (no public [Fact] or [Theory] method): not a pass.
            Console.WriteLine("no tests found");
            return 101;
        }
        Console.WriteLine($"{run} tests run, {s_found - run} filtered out");
        return 100;
    }

    private static bool IsVisible(Type type)
    {
        for (Type t = type; t != null; t = t.DeclaringType)
        {
            if (!(t.IsPublic || t.IsNestedPublic))
            {
                return false;
            }
        }
        return true;
    }

    // The attributes of the method, its containing types and its assembly, as
    // GetAttributesOnSelfAndContainingSymbols sees them.
    private static IEnumerable<CustomAttributeData> AttributesOnSelfAndContainingSymbols(MethodInfo method)
    {
        foreach (CustomAttributeData a in method.GetCustomAttributesData())
        {
            yield return a;
        }
        for (Type t = method.DeclaringType; t != null; t = t.DeclaringType)
        {
            foreach (CustomAttributeData a in t.GetCustomAttributesData())
            {
                yield return a;
            }
        }
        foreach (CustomAttributeData a in method.Module.GetCustomAttributesData())
        {
            yield return a;
        }
        foreach (CustomAttributeData a in method.Module.Assembly.GetCustomAttributesData())
        {
            yield return a;
        }
    }

    // Runs the tests of the method: the number run.
    // The test cases found ([Fact] and [Theory] cases, filtered out or not).
    private static int s_found;

    private static int RunTests(MethodInfo method)
    {
        bool fact = false;
        bool theory = false;
        List<object[]> data = new();
        List<CustomAttributeData> filters = new();
        bool hasXunitAttribute = method.GetCustomAttributesData().Any(a => a.AttributeType.Namespace == "Xunit");
        if (!hasXunitAttribute)
        {
            return 0;
        }
        foreach (CustomAttributeData a in AttributesOnSelfAndContainingSymbols(method))
        {
            bool skip = a.NamedArguments.Any(n => n.MemberName == "Skip");
            switch (a.AttributeType.FullName)
            {
                case "Xunit.ConditionalFactAttribute":
                    if (!skip) { filters.Add(a); fact = true; }
                    break;
                case "Xunit.FactAttribute":
                    if (!skip) { fact = true; }
                    break;
                case "Xunit.ConditionalTheoryAttribute":
                    if (!skip) { filters.Add(a); theory = true; }
                    break;
                case "Xunit.TheoryAttribute":
                    if (!skip) { theory = true; }
                    break;
                case "Xunit.ConditionalClassAttribute":
                case "Xunit.SkipOnPlatformAttribute":
                case "Xunit.ActiveIssueAttribute":
                case "Xunit.OuterLoopAttribute":
                case "Xunit.PlatformSpecificAttribute":
                case "Xunit.SkipOnMonoAttribute":
                case "Xunit.SkipOnTargetFrameworkAttribute":
                case "Xunit.SkipOnCoreClrAttribute":
                    filters.Add(a);
                    break;
                case "Xunit.InlineDataAttribute":
                    data.Add(((IReadOnlyCollection<CustomAttributeTypedArgument>)a.ConstructorArguments[0].Value)
                        .Select(arg => arg.Value).ToArray());
                    break;
            }
        }

        List<object[]> cases = new();
        if (fact)
        {
            if (method.GetParameters().Length == 0)
            {
                cases.Add(Array.Empty<object>());
            }
        }
        else if (theory)
        {
            cases.AddRange(data.Where(d => d.Length == method.GetParameters().Length));
        }
        s_found += cases.Count;
        if ((cases.Count == 0) || !ShouldRun(method, filters))
        {
            return 0;
        }

        foreach (object[] arguments in cases)
        {
            string name = $"{method.DeclaringType.FullName}.{method.Name}";
            Console.WriteLine($"Running {name}");
            if (method.IsStatic)
            {
                object result = method.Invoke(null, arguments);
                if ((method.ReturnType == typeof(int)) && fact && ((int)result != 100))
                {
                    throw new Exception($"{name} returned {result}, expected 100");
                }
            }
            else
            {
                object instance = Activator.CreateInstance(method.DeclaringType);
                try
                {
                    method.Invoke(instance, arguments);
                }
                finally
                {
                    (instance as IDisposable)?.Dispose();
                }
            }
        }
        return cases.Count;
    }

    private static bool ShouldRun(MethodInfo method, List<CustomAttributeData> filters)
    {
        foreach (CustomAttributeData a in filters)
        {
            IList<CustomAttributeTypedArgument> args = a.ConstructorArguments;
            switch (a.AttributeType.FullName)
            {
                case "Xunit.ConditionalFactAttribute":
                case "Xunit.ConditionalTheoryAttribute":
                case "Xunit.ConditionalClassAttribute":
                    if (args.Count == 1)
                    {
                        if (!Conditions(method.DeclaringType, args[0]))
                            return false;
                    }
                    else if (!Conditions((Type)args[0].Value, args[1]))
                    {
                        return false;
                    }
                    break;
                case "Xunit.OuterLoopAttribute":
                    // Filtered only in priority 0 builds.
                    break;
                case "Xunit.ActiveIssueAttribute":
                    if (args.Count == 3)
                    {
                        if (Conditions((Type)args[1].Value, args[2]))
                            return false;
                    }
                    else if (args.Count == 4)
                    {
                        if (SkipsLinux((int)args[1].Value) || (((int)args[2].Value & Netcoreapp) != 0) || (((int)args[3].Value & CoreCLR) != 0))
                            return false;
                    }
                    else if (args.Count == 2)
                    {
                        int value = (int)args[1].Value;
                        switch (args[1].ArgumentType.FullName)
                        {
                            case "Xunit.TestPlatforms":
                                if (SkipsLinux(value)) return false;
                                break;
                            case "Xunit.TestRuntimes":
                                if ((value & CoreCLR) != 0) return false;
                                break;
                            case "Xunit.TargetFrameworkMonikers":
                                if ((value & Netcoreapp) != 0) return false;
                                break;
                        }
                    }
                    break;
                case "Xunit.SkipOnMonoAttribute":
                    break;
                case "Xunit.SkipOnPlatformAttribute":
                    if (SkipsLinux((int)args[0].Value))
                        return false;
                    break;
                case "Xunit.PlatformSpecificAttribute":
                    if (SkipsLinux(~(int)args[0].Value))
                        return false;
                    break;
                case "Xunit.SkipOnTargetFrameworkAttribute":
                    if (((int)args[0].Value & Netcoreapp) != 0)
                        return false;
                    break;
                case "Xunit.SkipOnCoreClrAttribute":
                    if (!SkipOnCoreClrAllows(args))
                        return false;
                    break;
            }
        }
        return true;
    }

    // DecorateWithSkipOnPlatform for TargetOS=linux: skipped when the platforms include Linux.
    private static bool SkipsLinux(int platforms) => (platforms != 0) && ((platforms & Linux) != 0);

    // Every condition member (static bool property, field or method) of the type is true.
    private static bool Conditions(Type type, CustomAttributeTypedArgument names)
    {
        foreach (CustomAttributeTypedArgument name in (IReadOnlyCollection<CustomAttributeTypedArgument>)names.Value)
        {
            const BindingFlags flags = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Static | BindingFlags.FlattenHierarchy;
            string member = (string)name.Value;
            object value = type.GetProperty(member, flags)?.GetValue(null)
                ?? type.GetField(member, flags)?.GetValue(null)
                ?? type.GetMethod(member, flags, Type.EmptyTypes)?.Invoke(null, null)
                ?? throw new Exception($"condition member {type.FullName}.{member} not found");
            if (!(bool)value)
            {
                return false;
            }
        }
        return true;
    }

    // SkipOnCoreClr: the test modes and configurations through TestLibrary.CoreClrConfigurationDetection,
    // as the generated conditions do.
    private static bool SkipOnCoreClrAllows(IList<CustomAttributeTypedArgument> args)
    {
        int platforms = 0, modes = 0, configurations = 0;
        for (int i = 1; i < args.Count; i++)
        {
            switch (args[i].ArgumentType.FullName)
            {
                case "Xunit.TestPlatforms": platforms = (int)args[i].Value; break;
                case "Xunit.RuntimeTestModes": modes = (int)args[i].Value; break;
                case "Xunit.RuntimeConfiguration": configurations = (int)args[i].Value; break;
            }
        }
        if (modes == -1)
        {
            // RuntimeTestModes.Any: skipped on CoreCLR.
            return false;
        }
        if (SkipsLinux(platforms))
        {
            return false;
        }
        const int Checked = 1, Debug = 2, Release = 4;
        if ((configurations & (Checked | Debug | Release)) == (Checked | Debug | Release))
        {
            return false;
        }
        Type detection = Type.GetType("TestLibrary.CoreClrConfigurationDetection, TestLibrary", throwOnError: true);
        bool Is(string property) => (bool)detection.GetProperty(property, BindingFlags.Public | BindingFlags.Static).GetValue(null);
        if (((configurations & Debug) != 0) && Is("IsDebugRuntime")) return false;
        if (((configurations & Checked) != 0) && Is("IsCheckedRuntime")) return false;
        if (((configurations & Release) != 0) && Is("IsReleaseRuntime")) return false;
        // RuntimeTestModes (src/tests/Common/XUnitWrapperGenerator/RuntimeTestModes.cs).
        (int Flag, string Property, bool Skip)[] checks =
        {
            (1 << 0, "IsStressTest", false),     // RegularRun: runs only under a stress mode
            (1 << 1, "IsJitStress", true),
            (1 << 2, "IsJitStressRegs", true),
            (1 << 3, "IsJitMinOpts", true),
            (1 << 4, "IsTailCallStress", true),
            (1 << 5, "IsDisableR2R", true),
            (1 << 8, "IsTieredCompilation", true),
            (1 << 9, "IsHeapVerify", true),
        };
        foreach ((int flag, string property, bool skip) in checks)
        {
            if (((modes & flag) != 0) && (Is(property) == skip))
            {
                return false;
            }
        }
        const int GCStress3 = 1 << 6, GCStressC = 1 << 7;
        if (((modes & (GCStress3 | GCStressC)) == (GCStress3 | GCStressC)) ? Is("IsGCStress")
            : ((modes & GCStress3) != 0) ? Is("IsGCStress3")
            : ((modes & GCStressC) != 0) && Is("IsGCStressC"))
        {
            return false;
        }
        return true;
    }
}
