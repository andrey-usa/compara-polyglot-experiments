import java.nio.charset.StandardCharsets;
import org.graalvm.nativeimage.c.function.CFunction;
import org.graalvm.nativeimage.c.function.CLibrary;
import org.graalvm.nativeimage.c.type.CCharPointer;
import org.graalvm.nativeimage.c.type.CTypeConversion;
import org.graalvm.word.PointerBase;
import org.graalvm.word.WordFactory;
import sun.misc.Unsafe;

/**
 * One Billion Row Challenge in Java with Unsafe and C: Java starts the threads, adds up what they found and prints it, and C (scan.c) reads the rows.
 * Usage: rows-java-c FILE. A GraalVM native image, with the C code linked into it. The input has to follow the rules of the challenge.
 */
@CLibrary(value = "scan", requireStatic = true)
public final class RowsC {
  private static final Unsafe U;
  static {
    try {
      var f = Unsafe.class.getDeclaredField("theUnsafe");
      f.setAccessible(true);
      U = (Unsafe) f.get(null);
    } catch (ReflectiveOperationException e) {
      throw new ExceptionInInitializerError(e);
    }
  }

  @CFunction("rows_open") private static native void open(CCharPointer path);
  @CFunction("rows_scan") private static native void scan(PointerBase out);
  @CFunction("rows_exit") private static native void exit();

  public static void main(String[] args) throws Exception {
    if (args.length != 1) {
      System.err.println("usage: rows-java-c FILE");
      System.exit(2);
    }
    try (var path = CTypeConversion.toCString(args[0])) {
      open(path.get());
    }
    var threads = new Thread[Runtime.getRuntime().availableProcessors()];
    long results = U.allocateMemory(threads.length * 40L);
    for (int i = 1; i < threads.length; i++) {
      long out = results + i * 40L;
      threads[i] = new Thread(() -> scan(WordFactory.pointer(out)));
      threads[i].start();
    }
    scan(WordFactory.pointer(results));
    for (int i = 1; i < threads.length; i++) threads[i].join();

    var all = new Stations();
    var name = new byte[128];
    for (int i = 0; i < threads.length; i++) add(all, results + i * 40L, name);
    all.print();
    exit();
  }

  private static void add(Stations all, long result, byte[] name) {
    long n = U.getLong(result), slots = U.getLong(result + 8), used = U.getLong(result + 16), totals = U.getLong(result + 24), longs = U.getLong(result + 32);
    for (long i = 0; i < n; i++) {
      long key = slots + Integer.toUnsignedLong(U.getInt(used + i * 4)), t = totals + i * 24;
      if (U.getByte(key + 31) != 0) key = longs + U.getInt(key + 8) * 128L; // the stand-in of a long name
      int length = 0;
      for (byte b; (b = U.getByte(key + length)) != 0; length++) name[length] = b;
      all.add(new String(name, 0, length, StandardCharsets.UTF_8), U.getLong(t), U.getLong(t + 8), U.getInt(t + 16), U.getInt(t + 20));
    }
  }
}
