// Array creation and string constants.
//
//   newarray   looked up the array ClassDef by name on every execution
//   anewarray  additionally built the "[L<name>;" string on every execution
//   ldc        re-copied the UTF-8 out of the constant pool and re-hashed it
//              against the intern pool on every execution
//
// See CallBench for why this is not a MIDlet and why it throws at the end.
public class ArrayBench {
    static int acc;
    public ArrayBench() {}

    public void startApp() {
        int n = 0;
        for (int i = 0; i < 400000; i++) {
            byte[]   b = new byte[4];      // newarray
            int[]    v = new int[4];       // newarray
            Object[] o = new Object[2];    // anewarray
            String   s = "constant";       // ldc of a string
            n += b.length + v.length + o.length + s.length();
        }
        acc = n;
        throw new RuntimeException("done");
    }
}
