"""Writes the contender list; every program is $BIN/<name>. usage: config.py BIN THREADS > config.json"""
import json, os, sys
B, T = os.path.abspath(sys.argv[1]), sys.argv[2]
C = [
    ("rows-c",         "c",     ["{b}", "{data}"]),
    ("rows-rust",      "rust",  ["{b}", "{data}"]),
    ("austindonisan",  "c",     ["{b}", "{data}", T]),
    ("blood-official", "blood", ["{b}", "{data}"]),
    ("blood-ref-rust", "rust",  ["{b}", "{data}"]),
    ("davidhruby",     "rust",  ["{b}", "{data}", T]),
    ("bsayed",         "rust",  ["{b}"]),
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
