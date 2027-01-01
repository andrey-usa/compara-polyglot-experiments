import java.io.FileDescriptor;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.TreeMap;

/** The stations and their temperatures in tenths of a degree, ordered by UTF-16 units, as the challenge's own program orders them. */
final class Stations {
  private static final class Total {
    long n, sum;
    int min = Integer.MAX_VALUE, max = Integer.MIN_VALUE;
  }

  private final TreeMap<String, Total> all = new TreeMap<>();

  void add(String name, long n, long sum, int min, int max) {
    Total t = all.computeIfAbsent(name, k -> new Total());
    t.n += n;
    t.sum += sum;
    t.min = Math.min(t.min, min);
    t.max = Math.max(t.max, max);
  }

  void print() throws IOException {
    var s = new StringBuilder(all.size() * 40 + 16).append('{');
    all.forEach((name, t) -> {
      if (s.length() > 1) s.append(", ");
      long mean = Math.round(t.sum / 10.0 / t.n * 10.0); // half up, as the challenge's own program and the winner
      tenths(tenths(tenths(s.append(name).append('='), t.min).append('/'), mean).append('/'), t.max);
    });
    new FileOutputStream(FileDescriptor.out).write(s.append("}\n").toString().getBytes(StandardCharsets.UTF_8));
  }

  private static StringBuilder tenths(StringBuilder s, long v) {
    if (v < 0) s.append('-');
    return s.append(Math.abs(v) / 10).append('.').append((char) ('0' + Math.abs(v) % 10));
  }
}
