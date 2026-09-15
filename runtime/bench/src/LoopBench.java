// Control for CallBench: the same arithmetic, inlined by hand so the loop
// makes zero method calls.
//
// Its job is to stay flat. A change confined to the call path (frame
// allocation, invoke dispatch, per-invoke bookkeeping) should move CallBench
// and leave this alone; if both move by similar factors, whatever you
// measured was not the call path.
//
// See CallBench for why this is not a MIDlet and why it throws at the end.
public class LoopBench {
    static int acc;
    public LoopBench() {}

    public void startApp() {
        int x = 1;
        for (int i = 0; i < 3000000; i++) {
            x = (x + 3) + (x + 5) + (x ^ 0x5bf03635);
            x ^= (x << 3);
        }
        acc = x;
        throw new RuntimeException("done");
    }
}
