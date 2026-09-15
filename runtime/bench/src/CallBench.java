// Invoke-path microbenchmark: every iteration makes four Java-to-Java calls
// (two static leaves through a static mid, plus one virtual).
//
// Deterministic by construction — fixed iteration count, no clock, no I/O, no
// allocation — so run-to-run CPU time varies only with the machine, not with
// how far the workload happened to get.
//
// Not a MIDlet: VM::run only needs a no-arg constructor and startApp(), so
// there is nothing to compile against. The throw at the end kills the green
// thread, which is how the VM exits (Scheduler::thread_entry catches
// JvmException and marks the thread Dead; run_to_completion then returns).
public class CallBench {
    static int acc;
    public CallBench() {}

    static int leaf(int a, int b) { return a + b; }
    int virt(int a) { return a ^ 0x5bf03635; }
    static int mid(int a) { return leaf(a, 3) + leaf(a, 5); }

    public void startApp() {
        int x = 1;
        for (int i = 0; i < 3000000; i++) {
            x = mid(x) + virt(x);
            x ^= (x << 3);
        }
        // Consumed into a static so nothing above can be optimised away.
        acc = x;
        throw new RuntimeException("done");
    }
}
