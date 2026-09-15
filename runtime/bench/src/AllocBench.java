// Allocation and GC. Keeps a large primitive array live so each mark phase
// has to decide what to do with its payload: the collector scans every data
// word of an object whose ClassDef is non-null, and array classes are stubs
// with non-null ClassDefs, so byte[] contents were being scanned as if they
// were references.
//
// Pair with J2ME_GC_FORCE_EVERY=<n> to make the collection count deterministic
// instead of threshold-driven; run.sh does this via AllocBench.env.
//
// See CallBench for why this is not a MIDlet and why it throws at the end.
public class AllocBench {
    static byte[]   keep;
    static Object[] churn;
    static int      acc;

    public AllocBench() {}

    public void startApp() {
        // 4 MB of live primitive payload, filled with non-zero bytes so a
        // conservative scan finds plenty of plausible-looking handles.
        keep = new byte[4 * 1024 * 1024];
        for (int i = 0; i < keep.length; i += 7) keep[i] = (byte) (i + 1);

        churn = new Object[64];
        for (int i = 0; i < 100000; i++) {
            churn[i & 63] = new int[8];
        }
        acc = keep[1] + churn.length;
        throw new RuntimeException("done");
    }
}
