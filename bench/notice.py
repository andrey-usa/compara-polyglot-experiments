"""Prints a bench run as workflow annotations. usage: notice.py TITLE TABLE.txt RESULT.json"""
import json, sys
title, table, res = sys.argv[1], open(sys.argv[2], encoding="utf-8").read(), json.load(open(sys.argv[3]))
table = "\n".join(l[:170] for l in table[table.index("\nprogram"):].strip().split("\n"))
table += "\n" + "\n".join(f"{n}: {v['check'][:220]}" for n, v in res.items() if not v["runs"])
walls = json.dumps({n: [round(r["wall"] * 1000, 1) for r in v["runs"]] for n, v in res.items() if v["runs"]}, separators=(",", ":"))
for name, text in ((title, table), (title + " walls ms", walls)):
    text = text.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")
    print(f"::notice title={name}::{text}")
