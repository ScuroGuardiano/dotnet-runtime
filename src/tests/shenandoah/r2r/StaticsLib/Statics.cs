namespace ShenR2R;

// A static field of a value type with a reference: its box is allocated in the GC heap (not
// frozen). Code outside the version bubble of this assembly gets the address of the field from
// a ReadyToRun fixup (READYTORUN_FIXUP_FieldAddress) that unboxes the static.
public struct Holder
{
    public object? Obj;
    public long Count;
}

public static class Statics
{
    public static Holder S;
}
