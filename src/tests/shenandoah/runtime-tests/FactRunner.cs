// Entry point for the [Fact] tests of src/tests built by run-runtime-tests.sh (the test tree
// generates one with XUnitWrapperGenerator): runs every static [Fact] method of the assembly.
// A method returning int passes with 100. Exits with 100 when every test passed.
using System;
using System.Reflection;

internal static class ShenFactRunner
{
    private static int Main()
    {
        int failed = 0;
        int run = 0;
        foreach (Type type in typeof(ShenFactRunner).Assembly.GetTypes())
        {
            foreach (MethodInfo method in type.GetMethods(BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Static | BindingFlags.DeclaredOnly))
            {
                bool isFact = false;
                foreach (CustomAttributeData attribute in method.CustomAttributes)
                {
                    if (attribute.AttributeType.Name == "FactAttribute")
                    {
                        isFact = true;
                    }
                }
                if (!isFact || method.GetParameters().Length != 0)
                {
                    continue;
                }
                run++;
                string name = type.FullName + "." + method.Name;
                try
                {
                    object result = method.Invoke(null, null);
                    if ((result is int code) && (code != 100))
                    {
                        Console.WriteLine($"FAIL {name}: returned {code}");
                        failed++;
                    }
                    else
                    {
                        Console.WriteLine($"PASS {name}");
                    }
                }
                catch (TargetInvocationException e)
                {
                    Console.WriteLine($"FAIL {name}: {e.InnerException}");
                    failed++;
                }
            }
        }
        if (run == 0)
        {
            Console.WriteLine("FAIL no [Fact] method");
            return 1;
        }
        return (failed == 0) ? 100 : 101;
    }
}
