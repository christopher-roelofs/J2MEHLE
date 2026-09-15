// Virtual and interface dispatch. Each call site sees a single receiver type
// (monomorphic, the common shape in game code) so it exercises the inline
// cache's hit path rather than its miss path.
//
// See CallBench for why this is not a MIDlet and why it throws at the end.
public class VirtBench {
    interface Op { int apply(int x); }
    static class Add implements Op { public int apply(int x) { return x + 1; } }
    static class Xor implements Op { public int apply(int x) { return x ^ 7; } }

    static class Base { int step(int x) { return x + 2; } }
    static class Derived extends Base { int step(int x) { return x * 3; } }

    static int acc;
    public VirtBench() {}

    public void startApp() {
        Op   a = new Add();
        Op   b = new Xor();
        Base d = new Derived();
        int x = 1;
        for (int i = 0; i < 2000000; i++) {
            x = a.apply(x);     // invokeinterface, monomorphic
            x = b.apply(x);     // invokeinterface, monomorphic
            x = d.step(x);      // invokevirtual through an override
            x ^= (x << 3);
        }
        acc = x;
        throw new RuntimeException("done");
    }
}
