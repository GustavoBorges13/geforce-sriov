#!/usr/bin/env python3
"""Apply byte-pattern patch rows to a file, or to several files of one name in different folders.

usage: pattern_apply.py <rows.tsv> <version> <input-file> <output-file> [<input-file> <output-file> ...]
The rows of a file name that follow each other in the rows file form one row set (a comment line, an empty line or
another row ends it); a name can have several sets, one per build of the file (the 64-bit and the 32-bit libcuda).
Each input file must match every row of exactly one set <count> times, and no row of the other sets. A file whose code
is not there (a row found another number of times, or no set found; a newer driver build) is skipped: a warning on
stderr, no output file, and the other files are still applied. Bytes at a site that are neither old nor new, a file
that matches rows of two sets and a bad row are refused: no output written at all.
Exit: 0 ok (applied, already or skipped), 2 refused (no output written), 3 no row.
"""
import fnmatch
import hashlib
import os
import re
import sys


class Refused(Exception):
    pass


class Unmatched(Exception):
    """The file does not hold the code of its rows: it is skipped with a warning and left unchanged."""


def version_matches(field, version):
    """A row's version is the installed version itself or its major: 580 matches 580.x.y, 58x matches 580.x to 589.x."""
    return field == version or fnmatch.fnmatchcase(version.split(".")[0], field.replace("x", "?"))


def load_sets(path, version, name):
    """The row sets for this version and file name, in the order of the rows file."""
    sets, prev = [], None
    with open(path, encoding="utf-8") as f:
        for n, line in enumerate(f, 1):
            line = line.rstrip("\r\n")
            if not line.strip() or line.lstrip().startswith("#"):
                prev = None
                continue
            c = line.split("\t")
            if len(c) != 7:
                raise Refused(f"{path}:{n}: expected 7 tab-separated fields")
            glob, ver, pat, at, old, new, count = c
            # A row whose pattern is - names a file that needs no change (driver-files.sh reads it); it has nothing to apply.
            if pat == "-" or not (version_matches(ver, version) and fnmatch.fnmatchcase(name, glob)):
                prev = None
                continue
            row = (n, pat.split(), int(at), bytes.fromhex(old), bytes.fromhex(new), int(count))
            check(row)
            if prev != glob:
                sets.append([])
            sets[-1].append(row)
            prev = glob
    return sets


def check(row):
    n, pat, at, old, new, _ = row
    if len(old) != len(new) or not old:
        raise Refused(f"line {n}: old/new length mismatch or empty")
    if at < 0 or at + len(old) > len(pat):
        raise Refused(f"line {n}: change outside pattern")
    if any(t != "??" for t in pat[at:at + len(old)]):
        raise Refused(f"line {n}: the changed bytes must be wildcards in the pattern, so a rerun finds the new bytes")


def find(data, pat):
    rx = b"".join(b"." if t == "??" else re.escape(bytes.fromhex(t)) for t in pat)
    return [m.start() for m in re.finditer(b"(?=" + rx + b")", data, re.S)]


def plan(data, row, offs):
    """Return (sites, state) where state is 'apply' or 'already'."""
    n, _, at, old, new, count = row
    if len(offs) != count:
        raise Unmatched(f"line {n}: {len(offs)} matches, expected {count}")
    cur = [data[o + at:o + at + len(old)] for o in offs]
    if all(c == new for c in cur):
        return [o + at for o in offs], "already"
    if any(c != old for c in cur):
        raise Refused(f"line {n}: bytes at +{at} are neither old nor new in every match")
    return [o + at for o in offs], "apply"


def plan_file(src, data, sets):
    """Return [(row, offsets, sites, state)] for the one row set this file matches."""
    offs = {r[0]: find(data, r[1]) for s in sets for r in s}
    hit = [s for s in sets if any(offs[r[0]] for r in s)]
    if len(sets) == 1:
        rows = sets[0]
    elif len(hit) == 1:
        rows = hit[0]
    elif not hit:
        raise Unmatched("no row set matches")
    else:
        raise Refused(f"{src} matches rows of {len(hit)} row sets (lines {', '.join(str(s[0][0]) for s in hit)})")
    return [(r, offs[r[0]]) + plan(data, r, offs[r[0]]) for r in rows]


def sha(b):
    return hashlib.sha256(b).hexdigest()


def main(argv):
    if len(argv) < 5 or len(argv) % 2 == 0:
        print(__doc__, file=sys.stderr)
        return 2
    rows_path, version = argv[1:3]
    pairs = list(zip(argv[3::2], argv[4::2]))
    name = os.path.basename(pairs[0][0])
    written = []
    try:
        if any(os.path.basename(src) != name for src, _ in pairs):
            raise Refused("the input files must have one file name")
        sets = load_sets(rows_path, version, name)
        if not sets:
            print(f"no row for version {version} file {name}", file=sys.stderr)
            return 3
        done = []
        for src, dst in pairs:   # every file is planned before anything is written
            with open(src, "rb") as f:
                data = f.read()
            try:
                done.append((dst, data, plan_file(src, data, sets)))
            except Unmatched as e:
                print(f"warning: {src}: {e}; skipping this file, it is left unchanged", file=sys.stderr)
        outs = []
        for dst, data, plans in done:
            out = bytearray(data)
            for row, _, sites, st in plans:
                if st == "apply":
                    for s in sites:
                        out[s:s + len(row[4])] = row[4]
            written.append(dst)
            with open(dst, "wb") as f:
                f.write(out)
            with open(dst, "rb") as f:
                back = f.read()
            if back != out:   # out differs from data only at the planned sites
                raise Refused(f"verification of output {dst} failed")
            outs.append(out)
    except Refused as e:
        for dst in written:
            os.unlink(dst)
        print(f"refused: {e}", file=sys.stderr)
        return 2
    allrows = [r for s in sets for r in s]
    for (_, data, plans), out in zip(done, outs):
        h_in, h_out = sha(data), sha(out)
        for row, offs, _, st in plans:
            tag = "already " if st == "already" else ""
            print(f"{allrows.index(row)} {tag}{len(offs)} {','.join(hex(o) for o in offs)} {h_in} {h_out}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
