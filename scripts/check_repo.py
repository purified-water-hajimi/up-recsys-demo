import argparse
import glob
import os
import re
import sqlite3
import subprocess
import sys

STD_SKIP = {
    "WIN32_LEAN_AND_MEAN",
    "WSAGetLastError",
    "memory_order_acq_rel",
    "memory_order_acquire",
    "memory_order_release",
    "memory_order_relaxed",
    "SQLITE_OPEN_READONLY",
    "SQLITE_OPEN_READWRITE",
    "SQLITE_OPEN_CREATE",
    "SQLITE_TRANSIENT",
    "SQLITE_ROW",
    "SQLITE_DONE",
    "SQLITE_OK",
    "AF_INET",
    "SOCK_STREAM",
    "IPPROTO_TCP",
    "SOL_SOCKET",
    "SO_REUSEADDR",
    "SO_RCVTIMEO",
    "SO_SNDTIMEO",
    "INVALID_SOCKET",
    "SOCKET_ERROR",
    "INADDR_ANY",
    "SD_BOTH",
    "WSADATA",
    "WSAStartup",
    "WSACleanup",
    "MAKEWORD",
}

ALLOW_INC = {
    "models.h": set(),
    "data_store.h": {"models.h"},
    "data_store.cpp": {"data_store.h"},
    "recall.h": {"data_store.h", "models.h"},
    "recall.cpp": {"recall.h"},
    "ranker.h": {"data_store.h", "models.h"},
    "ranker.cpp": {"ranker.h"},
    "ab_eval.h": {"data_store.h", "models.h"},
    "ab_eval.cpp": {"recsys_service.h"},
    "recsys_service.h": {"ab_eval.h", "data_store.h", "models.h", "ranker.h", "recall.h"},
    "recsys_service.cpp": {"recsys_service.h"},
    "http_server.h": {"recsys_service.h"},
    "http_server.cpp": {"http_server.h"},
    "main.cpp": {"data_store.h", "http_server.h", "recsys_service.h"},
}


def split_words(ident):
    s = ident.strip("_")
    if not s:
        return []
    words = []
    for p in [x for x in s.split("_") if x]:
        sub = re.findall(r"[A-Z]+(?=[A-Z][a-z]|$)|[A-Z]?[a-z]+|[0-9]+", p)
        words.extend(sub if sub else [p])
    return words


def strip_str(code):
    return re.sub(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'', '""', code)


def chk_comments(root):
    files = sorted(
        glob.glob(os.path.join(root, "src", "*.*"))
        + glob.glob(os.path.join(root, "tests", "*.*"))
        + glob.glob(os.path.join(root, "scripts", "*.py"))
        + glob.glob(os.path.join(root, "sql", "*.sql"))
        + [os.path.join(root, "build.ps1")]
    )
    bad = []
    for f in files:
        txt = strip_str(open(f, encoding="utf-8").read())
        if f.endswith(".py") or f.endswith(".ps1"):
            hits = re.findall(r"#.*", txt)
        elif f.endswith(".sql"):
            hits = re.findall(r"--.*|/\*[\s\S]*?\*/", txt)
        else:
            hits = re.findall(r"//.*|/\*[\s\S]*?\*/", txt)
        if hits:
            bad.append(f"{os.path.relpath(f, root)} ({len(hits)})")
    if bad:
        return False, "comments found in: " + ", ".join(bad)
    return True, f"0 comments across {len(files)} files"


def chk_names(root):
    files = sorted(
        glob.glob(os.path.join(root, "src", "*.*"))
        + glob.glob(os.path.join(root, "tests", "*.*"))
        + glob.glob(os.path.join(root, "scripts", "*.py"))
    )
    bad = {}
    for f in files:
        txt = strip_str(open(f, encoding="utf-8").read())
        for m in re.finditer(r"\b[A-Za-z_][A-Za-z0-9_]*\b", txt):
            tok = m.group(0)
            if tok in STD_SKIP or tok.startswith("sqlite3_") or tok.startswith("SQLITE_"):
                continue
            if len(split_words(tok)) > 3:
                bad.setdefault(tok, set()).add(os.path.relpath(f, root))
    if bad:
        items = [f"{k}@{sorted(v)}" for k, v in sorted(bad.items())[:8]]
        return False, f"{len(bad)} identifiers >3 words: " + "; ".join(items)
    return True, f"0 identifiers >3 words across {len(files)} files"


def chk_ps1(root):
    p = os.path.join(root, "build.ps1")
    txt = open(p, encoding="utf-8").read()
    if re.search(r"[A-Za-z]:\\Users\\|D:\\visual", txt, re.I):
        return False, "hardcoded machine path found in build.ps1"
    return True, "build.ps1 uses env/auto-discovery"


def chk_bounds(root):
    files = sorted(glob.glob(os.path.join(root, "src", "*.*")))
    bad = []
    for f in files:
        name = os.path.basename(f)
        raw = open(f, encoding="utf-8").read()
        incs = set(re.findall(r'#include\s+"([^"]+)"', raw))
        if name not in ALLOW_INC:
            bad.append(f"unregistered module: src/{name}")
            continue
        extra = incs - ALLOW_INC[name]
        if extra:
            bad.append(f"src/{name} forbidden include: {sorted(extra)}")
        if name != "data_store.cpp" and re.search(r"#include\s*[<\"](sqlite3\.h)[>\"]", raw):
            bad.append(f"src/{name} directly includes sqlite3.h")
    if bad:
        return False, "; ".join(bad)
    return True, f"{len(files)} src files comply with layered boundaries"


def chk_build(root):
    r = subprocess.run(
        ["powershell", "-ExecutionPolicy", "Bypass", "-File", "build.ps1"],
        cwd=root,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    if r.returncode != 0:
        return False, (r.stdout + "\n" + r.stderr).strip()[-300:]
    return True, "build.ps1 succeeded"


def chk_tests(root):
    exe = os.path.join(root, "bin", "test_recsys.exe")
    if not os.path.exists(exe):
        return False, "bin/test_recsys.exe not found"
    r = subprocess.run(
        [exe, os.path.join("data", "recsys.db")],
        cwd=root,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    left = glob.glob(os.path.join(root, "data", "test_*"))
    if r.returncode != 0:
        return False, (r.stdout + "\n" + r.stderr).strip()[-300:]
    if left:
        return False, f"leftover temp files: {left}"
    m = re.search(r"TEST SUMMARY:\s*(\d+)\s*passed,\s*(\d+)\s*failed", r.stdout)
    if not m or int(m.group(2)) != 0:
        return False, "missing or failing test summary"
    return True, f"{m.group(1)} passed, 0 failed, 0 leftover temp files"


def chk_sql(root):
    db = os.path.join(root, "data", "recsys.db")
    sql_p = os.path.join(root, "sql", "analytics_queries.sql")
    conn = sqlite3.connect(db)
    stmts = [s.strip() for s in open(sql_p, encoding="utf-8").read().split(";") if s.strip()]
    ok = 0
    try:
        for s in stmts:
            conn.execute(s).fetchall()
            ok += 1
    except Exception as e:
        conn.close()
        return False, f"SQL query #{ok + 1} failed: {e}"
    conn.close()
    return True, f"{ok}/{len(stmts)} SQL queries passed"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--skip-build", action="store_true")
    args = ap.parse_args()

    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    gates = [
        ("G1_COMMENTS", chk_comments),
        ("G2_SHORT_NAMES", chk_names),
        ("G3_PORTABLE_PS1", chk_ps1),
        ("G4_BOUNDARIES", chk_bounds),
    ]
    if not args.skip_build:
        gates.append(("G5_BUILD", chk_build))
    gates.extend([
        ("G6_UNIT_TESTS", chk_tests),
        ("G7_SQL_QUERIES", chk_sql),
    ])

    fails = 0
    for name, fn in gates:
        ok, msg = fn(root)
        tag = "PASS" if ok else "FAIL"
        print(f"[{tag}] {name}: {msg}")
        if not ok:
            fails += 1

    print(f"=== REPO CHECK: {len(gates) - fails}/{len(gates)} passed ===")
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
