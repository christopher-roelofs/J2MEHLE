// checkcast: a cast that must succeed (class and interface) and one that must
// throw ClassCastException. box() hides the concrete type so javac cannot fold
// the casts away at compile time.
//
// Results are signalled by the *class* of the thrown exception, not its
// message: athrow reports the throwable's runtime type, so the class name is
// what reaches the log.
public class CastTest {
    interface Marker {}
    static class A {}
    static class B extends A implements Marker {}

    static class PASS_checkcast extends RuntimeException {}
    static class FAIL_widening  extends RuntimeException {}
    static class FAIL_no_CCE    extends RuntimeException {}

    static Object box(Object o) { return o; }

    public CastTest() {}

    public void startApp() {
        Object o = box(new B());
        A a = (A) o;             // checkcast to a superclass — must pass
        Marker m = (Marker) o;   // checkcast to an interface — must pass
        if (a == null || m == null) throw new FAIL_widening();

        boolean threw = false;
        try {
            B b = (B) box(new A());   // must throw
            threw = (b == null);
        } catch (ClassCastException e) {
            threw = true;
        }
        if (!threw) throw new FAIL_no_CCE();

        throw new PASS_checkcast();
    }
}
