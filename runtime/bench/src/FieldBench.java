// Field-access path: getfield/putfield (quickened on first execution) and
// getstatic/putstatic (not quickened — every execution re-runs the resolve,
// a non-inlined initialize_class call, and the descriptor string compares
// behind FieldDef::is_long/is_double).
//
// See CallBench for why this is not a MIDlet and why it throws at the end.
public class FieldBench {
    static int  sNarrow;
    static long sWide;
    int  a, b;
    long w;

    public FieldBench() {}

    public void startApp() {
        FieldBench o = new FieldBench();
        for (int i = 0; i < 2000000; i++) {
            o.a = o.b + i;          // putfield / getfield
            o.b = o.a ^ 3;
            o.w = o.w + o.a;        // wide instance field
            sNarrow = sNarrow + o.b;   // getstatic / putstatic
            sWide   = sWide + 1;       // wide static
        }
        sNarrow += (int) o.w + (int) sWide;
        throw new RuntimeException("done");
    }
}
