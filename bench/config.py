"""Writes the contender list; every program is $BIN/<name>. usage: config.py BIN THREADS > config.json"""
import json, os, sys
B, T = os.path.abspath(sys.argv[1]), sys.argv[2]
C = [
    ("rows-c-before", "c", ["{b}", "{data}"]),
    ("rows-c-a", "c", ["{b}", "{data}"]),
    ("rows-c-pgo", "c", ["{b}", "{data}"]),
    ("rows-cpp", "c", ["{b}", "{data}"]),
    ("rows-cpp-gcc", "c", ["{b}", "{data}"]),
    ("rows-c",         "c",     ["{b}", "{data}"]),
    ("rows-rust",      "rust",  ["{b}", "{data}"]),
    ("rows-zig",       "zig",   ["{b}", "{data}"]),
    ("rows-odin",      "odin",  ["{b}", "{data}"]),
    ("rows-blood",     "blood", ["{b}", "{data}"]),
    ("rows-blood-safe",           "blood", ["{b}", "{data}"]),
    ("rows-blood-safe-unchecked", "blood", ["{b}", "{data}"]),
    ("rows-blood-safe-v3",        "blood", ["{b}", "{data}"]),
    ("rows-blood-safe-mapped",    "blood", ["{b}", "{data}"]),
    ("rows-blood-safe-ahead",     "blood", ["{b}", "{data}"]),
    ("rows-blood-safe-copied",    "blood", ["{b}", "{data}"]),
    ("rows-blood-safe-off16",     "blood", ["{b}", "{data}"]),
    ("rows-rust-safe",            "rust",  ["{b}", "{data}"]),
    ("rows-rust-safe-unchecked",  "rust",  ["{b}", "{data}"]),
    ("rows-rust-safe-v3",         "rust",  ["{b}", "{data}"]),
    ("rows-rust-safe-off16",      "rust",  ["{b}", "{data}"]),
    ("rows-java-c",    "java",  ["{b}", "{data}"]),
    ("rows-java",      "java",  ["{b}", "{data}"]),
    ("thomaswue",      "java",  ["{b}"]),
    ("artsiomkorzun",  "java",  ["{b}"]),
    ("rows-blood-before","blood", ["{b}", "{data}"]),
    ("tah-c",           "c",     ["{b}", "{data}"]),
    ("tah-c-native",    "c",     ["{b}", "{data}"]),
    ("tah-rust",        "rust",  ["{b}", "{data}"]),
    ("tah-rust-native", "rust",  ["{b}", "{data}"]),
    ("tah-zig",         "zig",   ["{b}", "{data}"]),
    ("tah-zig-native",  "zig",   ["{b}", "{data}"]),
    ("tah-odin",        "odin",  ["{b}", "{data}"]),
    ("tah-odin-native", "odin",  ["{b}", "{data}"]),
    ("tah-blood",       "blood", ["{b}", "{data}"]),
    ("tah-blood-native","blood", ["{b}", "{data}"]),
    ("austindonisan",  "c",     ["{b}", "{data}", T]),
    ("blood-official", "blood", ["{b}", "{data}"]),
    ("blood-native",   "blood", ["{b}", "{data}"]),
    ("davidhruby",     "rust",  ["{b}", "{data}", T]),
    ("beowolx",        "rust",  ["{b}", "{data}"]),
    ("superioone",     "rust",  ["{b}", "{data}"]),
    ("lehuyduc",       "c",     ["/bin/sh", "-c", "{b} {data} > /dev/null && exec cat result.txt"]),
    ("graphicsman",    "c",     ["{b}"]),
    ("noahfalk",       "cs",    ["{b}", "{data}"]),
]
out = [{"name": n, "lang": l, "argv": [a.replace("{b}", f"{B}/{n}") for a in argv],
        "env": {"BLOOD_THREADS": T, "THREADS": T, "RAYON_NUM_THREADS": T}}
       for n, l, argv in C if os.path.exists(f"{B}/{n}")]
# The winning Java entry gives the output that the others are checked against. It runs once
# per file on a plain JVM and is not timed.
java = {"name": "winner", "lang": "java", "timed": False,
        "argv": [os.environ["JAVA_HOME_21_X64"] + "/bin/java", "-Dstdout.encoding=UTF-8", "--enable-preview", "-cp", os.path.abspath("classes"),
                 "dev.morling.onebrc.CalculateAverage_thomaswue", "--worker"]}
print(json.dumps({"reference": "winner", "base": "austindonisan", "contenders": [java] + out}, indent=1))
