#!/usr/bin/env python3
# ====================================================================
#  b.py - WDK build harness (turn 31: CWD-aware - lives on PATH)
#
#  USAGE (in a WDK setenv window, e.g. after
#    C:\WinDDK7600.16385.1\bin\setenv.bat C:\WinDDK7600.16385.1 fre x64)
#    cd to the project folder, then:
#    NOTE: the WDK 7600.16385.1 environment is the toolchain we have; the
#    target OS is Windows 10 Plus (see the project headers).  The "WIN7"
#    env name that older setenv invocations pass is a WDK build-flavour
#    label, not a target-OS statement - ignore it.
#      python b.py            (or:  py -3 b.py ; args pass through:
#      python b.py -cZ        = clean rebuild - the RITUAL for the
#                              first build after extracting a zip)
#    THE TOOLWORKS ON THE CURRENT DIRECTORY. It does NOT care where
#    b.py itself lives - put one copy on PATH (per user decree, turn
#    31) and drive every project from a single place; the turn-29
#    "chdir to b.py's folder" behavior is GONE as of turn 31. All
#    state (.bstate, build*.err, exe promotion) is per-CWD-project.
#
#  WHAT IT DOES, end to end
#    1. fix_dates    - pin FUTURE-dated top-level files to now
#                      (second-precise). Kills the classic "nmake:
#                      _objects.mac was changed during the build
#                      process" loop, which is really a clock-vs-mtime
#                      complaint about future-stamped sources.
#    2. preflight    - need a 'sources' file in the CURRENT directory;
#                      TARGETNAME is parsed out of it (default
#                      'memmb'), so the same b.py works in ANY
#                      single-target WDK folder.
#    3. TRAP CHECK   - see THE THREE TRAPS below.
#    4. build -g <args> via os.system: console COLOR passes through,
#                      build.exe's red error recaps stay red.
#    5. classify newest build*_*.err:
#         EMPTY  -> proceed.  REAL -> report to clipboard, fail.
#         BENIGN -> only the known _objects.mac quirk lines: one
#                   same-args retry, then proceed.
#    6. STALE-OBJ GUARD - see traps. May upgrade to ONE clean retry.
#    7. promote: newest obj-built <target>.exe byte-compared against
#       .\<target>.exe; copied here only when different. The raw
#       build exit code never vetoes promotion - the .err decides.
#    8. on REAL failure: .err + matching .wrn (where /WX warning
#       numbers actually live, e.g. the C4530 behind a C2220) go to
#       the clipboard via clip.exe, ready to paste back.
#
#  THE THREE TRAPS (why this harness exists at all)
#  Timestamps lie in two directions and build systems trust them:
#   * FUTURE stamps (clock skew, zip from the future) -> nmake loops
#     on "_objects.mac was changed". Defense: fix_dates (step 1).
#   * PAST stamps landing on an existing obj tree -> nmake sees
#     obj NEWER than source and silently SKIPS compiling, linking
#     objects built from OLDER source. Sources of past stamps: zip
#     files with deliberately dated-back entries (OUR zips!), and
#     stamp-preserving sync tools (robocopy /MIR, some VCS ops).
#     Three turns of the ds_stl saga died to this: the link errors
#     stayed BYTE-IDENTICAL across three different sources because
#     nothing had recompiled since the first successful compile.
#     Honest edits can NEVER trigger this - editors move mtimes
#     forward - which is exactly what makes it detectable. Defenses:
#     (a) SIGNATURE CHECK (pre-build): b.py keeps a state file,
#         ".bstate", listing the relevant top-level sources
#         (name + size) and the clock of the previous run. If the
#         set changed but NONE of those files has an mtime newer
#         than the previous run (50 ms quantization grace - a 2 s
#         grace swallowed rapid honest edit+build loops and cleaned
#         every time; preserved stamps are always DAYS old, they
#         don't need the slack), the change arrived with preserved
#         (lying) stamps while a newer obj tree may exist -> this
#         run is upgraded to CLEAN (-c) once, loudly. Never fires
#         on honest edits, never on plain reruns, never on the
#         first-ever run in a folder (no baseline - a one-line hint
#         about -cZ is printed instead, once, ever).
#     (b) STALE-OBJ GUARD (post-build, error path only): if the
#         build produced errors yet NO .obj under any obj* subtree
#         was written during this run, nmake compiled NOTHING and
#         the failure came from old objects -> one CLEAN retry
#         (-cZ equivalent: -c plus your args). Never fires when a
#         compile genuinely happened (fresh .obj exists), never in
#         the success path, and suppressed when you already passed
#         a -c* flag.
#     (c) residual blind spot, by design: a stamp-preserving drop
#         whose files are SIZE-IDENTICAL is invisible to (a), and a
#         PARTIALLY stale obj tree (some files compiled, one didn't)
#         is invisible to (b). The ritual covers both: after ANY
#         extraction/sync onto a built tree, run  python b.py -cZ
#         once. On big projects that's a conscious choice; on small
#         ones it's free.
#  Everything defensive here is ONLY-when-warranted: healthy,
#  incremental builds are never cleaned, so compile time stays put.
#
#  GENERICITY NOTES for reuse
#   * Single-target folders (one TARGETNAME in sources). For a 'dirs'
#     multi-project tree, drop one b.py per leaf folder.
#   * "obj tree" is detected component-wise: a file counts only if a
#     DIRECTORY named obj* contains it - safe in projects whose own
#     names contain the letters o-b-j.
#   * .bstate is per-machine state: never check it in, never zip it.
# ====================================================================
import os, sys, glob, shutil, subprocess, time

# Retry once on the benign "_objects.mac was changed" nmake quirk.
# This error is cosmetic - the build actually succeeds. Set to False
# to skip the retry and treat the quirk as a real error (fail fast).
RETRY_BENIGN_OBJECTS_MAC_QUIRK = True

# Retry once with CLEAN when build fails but no .obj files were written
# during this run (stale objects from preserved timestamps). Set to False
# to fail fast instead of forcing a clean rebuild.
RETRY_STALE_OBJ_GUARD = False

BENIGN_MARKS = ("errors in directory", "_objects.mac was changed")
STATE_FILE = ".bstate"
SIG_EXTS = (".c", ".cc", ".cpp", ".cxx", ".h", ".hpp", ".rc", ".ico",
            ".mc", ".def", ".asm", ".idl")
SIG_NAMES = ("sources", "sources.", "dirs", "makefile", "makefile.inc")

def log(msg):
    print("[b] " + msg)

def fix_dates():
    """Pin FUTURE-dated top-level files to now (second-precise)."""
    now = time.time()
    for f in os.listdir("."):
        if not os.path.isfile(f):
            continue
        try:
            mt = os.path.getmtime(f)
        except OSError:
            continue
        if mt > now:
            os.utime(f, (now, now))
            old = time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(mt))
            log("pinned from the future: %s (was %s)" % (f, old))

def signature():
    """Relevant top-level build sources: dict name -> (size, mtime)."""
    sig = {}
    for f in os.listdir("."):
        if not os.path.isfile(f):
            continue
        low = f.lower()
        if low == STATE_FILE:
            continue
        if low.endswith(SIG_EXTS) or low in SIG_NAMES:
            try:
                st = os.stat(f)
            except OSError:
                continue
            sig[f] = (st.st_size, st.st_mtime)
    return sig

def read_state():
    """-> (when, namesize_set) or None. Corrupt/absent => None."""
    try:
        lines = open(STATE_FILE, "r").read().splitlines()
        when = float(lines[0])
        ns = set()
        for ln in lines[1:]:
            size, name = ln.split("\t", 1)
            ns.add((name, int(size)))
        return when, ns
    except (OSError, ValueError, IndexError):
        return None

def write_state(sig):
    try:
        with open(STATE_FILE, "w") as fh:
            fh.write("%f\n" % time.time())
            for name in sorted(sig):
                fh.write("%d\t%s\n" % (sig[name][0], name))
    except OSError:
        pass        # guards silently degrade; the build never suffers

def read_target():
    target = "memmb"
    if os.path.exists("sources"):
        for line in open("sources", "r", errors="replace"):
            s = line.strip()
            if s.upper().startswith("TARGETNAME="):
                t = s.split("=", 1)[1].strip().split()[0]
                if t:
                    target = t
                break
    return target

def newest_err():
    cands = glob.glob("build*_*.err")
    if not cands:
        return None
    return max(cands, key=os.path.getmtime)

def classify(errf):
    """-> 'EMPTY' / 'BENIGN' / 'REAL'"""
    if not errf or not os.path.exists(errf):
        return "EMPTY"
    if os.path.getsize(errf) == 0:
        return "EMPTY"
    real = []
    for line in open(errf, "r", errors="replace"):
        low = line.lower()
        if any(m in low for m in BENIGN_MARKS):
            continue
        if line.strip():
            real.append(line)
    return "REAL" if real else "BENIGN"

def clip_report(errf):
    """err + matching .wrn (where /WX warning numbers actually live)
    -> clipboard via clip.exe."""
    data = open(errf, "rb").read()
    wrn = errf[:-4] + ".wrn" if errf.lower().endswith(".err") else None
    if wrn and os.path.exists(wrn):
        data += ("\r\n\r\n===== %s =====\r\n" % wrn).encode("ascii")
        data += open(wrn, "rb").read()
    try:
        p = subprocess.Popen("clip", stdin=subprocess.PIPE)
        p.communicate(data)
        log("the error report (.err + .wrn) is on the clipboard - just paste it back.")
    except OSError:
        log("(clip.exe unavailable - read %s and its .wrn directly)" % errf)

def in_obj_tree(path):
    """True iff a DIRECTORY component (not the file name) starts with
    'obj' - component-wise, so a project NAMED 'objtool' doesn't make
    every file look like build output."""
    parts = os.path.normpath(path).split(os.sep)[:-1]
    return any(p.lower().startswith("obj") for p in parts)

def obj_files():
    """All .obj under obj* subtrees -> [(mtime, path)]."""
    out = []
    for root, _dirs, files in os.walk("."):
        if not in_obj_tree(os.path.join(root, "x")):
            continue
        for f in files:
            if f.lower().endswith(".obj"):
                p = os.path.join(root, f)
                try:
                    out.append((os.path.getmtime(p), p))
                except OSError:
                    pass
    return out

def newest_obj_exe(name):
    hits = []
    for root, _dirs, files in os.walk("."):
        for f in files:
            if f.lower() == name.lower():
                p = os.path.join(root, f)
                if in_obj_tree(p):      # the shipped .\target.exe must not match
                    try:
                        hits.append((os.path.getmtime(p), p))
                    except OSError:
                        pass
    return max(hits)[1] if hits else None

def promote(target):
    exe = target + ".exe"
    newexe = newest_obj_exe(exe)
    if not newexe:
        print("no %s found under obj*\\ - did the build produce one?" % exe)
        return 1
    if os.path.exists(exe):
        if open(newexe, "rb").read() == open(exe, "rb").read():
            print("build OK: binary unchanged - keeping existing .\\" + exe)
            return 0
    shutil.copyfile(newexe, exe)
    print("build OK: binary new/changed - copied to .\\%s  (from %s)" % (exe, newexe))
    return 0

def has_clean_flag(args):
    """True if a clean variant (-c / -cZ / /c...) was already passed."""
    for a in args:
        if a[:1] in ("-", "/") and "c" in a[1:].lower():
            return True
    return False

def main():
    # turn 31: NO chdir to the script's folder - the tool builds the
    # CURRENT directory, wherever b.py lives (single copy on PATH).
    if "BASEDIR" not in os.environ:
        print("BASEDIR is not set - run the WDK setenv first, e.g.:")
        print("  C:\\WinDDK7600.16385.1\\bin\\setenv.bat C:\\WinDDK7600.16385.1 fre x64 WIN7")
        return 2
    if not os.path.exists("sources"):
        print("no 'sources' file in the current directory (%s) - this\n"
              "harness builds single-target WDK folders (TARGETNAME in sources).\n"
              "cd to the project folder first." % os.getcwd())
        return 2
    fix_dates()
    target = read_target()
    log("folder: %s" % os.getcwd())
    log("target: %s.exe" % target)
    args = sys.argv[1:]

    # --- TRAP (a): preserved-stamp rewrite with a possibly-newer obj tree
    sig = signature()
    state = read_state()
    # Call the WDK executable explicitly; this project also has build.bat.
    cmd = "build.exe -g" + (" " + " ".join(args) if args else "")
    if state is None:
        log("first run in this folder (no .bstate yet) - if this tree was")
        log("just extracted/synced onto an older build, run once: python b.py -cZ")
    elif not has_clean_flag(args):
        when, ns_old = state
        ns_now = set((n, s[0]) for n, s in sig.items())
        if ns_now != ns_old:
            moved = [n for n, (s, mt) in sig.items() if mt > when + 0.05]
            if not moved:
                log("PRESERVED-STAMP TRAP: the source set changed since the last")
                log("run, yet no source clock moved forward - the change arrived")
                log("via a stamp-preserving tool (zip extract, robocopy /MIR),")
                log("so nmake would silently reuse your older objects.")
                log("Upgrading this run to CLEAN (-c) once...")
                cmd = cmd.replace("build.exe -g", "build.exe -g -c", 1)

    t0 = time.time()                    # stale-obj guard's reference
    print(">> " + cmd)
    rc = os.system(cmd)                 # color passthrough - the whole point
    errf, klass = newest_err(), classify(newest_err())

    if klass == "BENIGN":
        if RETRY_BENIGN_OBJECTS_MAC_QUIRK:
            print()
            log("err file shows only the known _objects.mac quirk - retrying build once...")
            rc = os.system(cmd)
            errf, klass = newest_err(), classify(newest_err())
            if klass == "BENIGN":
                log("quirk also present after retry (cosmetic; build output is fine) - proceeding.")
        else:
            log("RETRY_BENIGN_OBJECTS_MAC_QUIRK=False - treating quirk as real error (fail fast).")
            klass = "REAL"

    if klass == "REAL" and not has_clean_flag(args) and " -c" not in cmd:
        objs = obj_files()
        fresh = [p for (mt, p) in objs if mt >= t0 - 1.0]
        if objs and not fresh:
            if RETRY_STALE_OBJ_GUARD:
                # TRAP (b): errors, yet nothing compiled during this run.
                print()
                log("STALE-OBJ GUARD: errors, but no .obj under obj* was written in")
                log("this run - nmake considered the objects up to date and SKIPPED")
                log("the compile, so this failure came from OLDER objects.")
                log("Retrying CLEAN once...")
                cmd = "build.exe -g -c" + (" " + " ".join(args) if args else "")
                print(">> " + cmd)
                rc = os.system(cmd)
                errf, klass = newest_err(), classify(newest_err())
            else:
                log("RETRY_STALE_OBJ_GUARD=False - treating stale-obj failure as real error (fail fast).")

    if klass == "REAL":
        print()
        print("build FAILED (rc=%d) - see %s and the matching build log" % (rc, errf))
        clip_report(errf)
        write_state(sig)
        return 1

    if rc != 0:
        log("note: build exit code %d - no real errors in report, continuing anyway." % rc)
    r = promote(target)
    write_state(sig)
    return r

if __name__ == "__main__":
    sys.exit(main())
