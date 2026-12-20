"""Run the game for automated tests without touching the desktop: it gets a Windows desktop of its own
(so it never takes the focus or the keyboard), muted sound, and key presses written to a file that
MMCDA.dll reads (MMCDA_TESTKEYS). Used as a module, or:

  python -I gametest.py <game folder> race <type>[,<type>...] [seconds] [--speed 10] [--jobs 4]
                        [--shot out.bmp] [--env NAME=value ...] [--same]

<type>: the front end's game type (0 Practice, 1 Single Race, 3 League, 4 Knockout, 5 Team Play).
Each run has a folder of its own with copies of the settings, so several can run at once (--jobs) and the
player's files are never touched; seconds are game time, run --speed times as fast. --same runs each type twice and compares where every car
is at every step. Screenshots are the Vulkan renderer's own (vkshot.req).
"""
import _winapi, ctypes, ctypes.wintypes as W, mmap, os, shutil, struct, sys, tempfile, time
from concurrent.futures import ThreadPoolExecutor

k32 = ctypes.WinDLL("kernel32", use_last_error=True); u32 = ctypes.WinDLL("user32", use_last_error=True)
u32.CreateDesktopW.restype = ctypes.c_void_p
k32.OpenProcess.restype = ctypes.c_void_p
KEYS = {"ENTER": 0x1C, "ESC": 0x01, "UP": 0xC8, "DOWN": 0xD0, "LEFT": 0xCB, "RIGHT": 0xCD, "SPACE": 0x39, "F10": 0x44}


class STARTUPINFO(ctypes.Structure):
    _fields_ = [("cb", W.DWORD), ("res", W.LPWSTR), ("desktop", W.LPWSTR), ("title", W.LPWSTR)] + \
               [(n, W.DWORD) for n in ("x", "y", "cx", "cy", "cc", "cr", "fill", "flags")] + \
               [("show", W.WORD), ("res2", W.WORD), ("res3", ctypes.c_void_p), ("i", W.HANDLE), ("o", W.HANDLE), ("e", W.HANDLE)]


class PROCINFO(ctypes.Structure):
    _fields_ = [("process", W.HANDLE), ("thread", W.HANDLE), ("pid", W.DWORD), ("tid", W.DWORD)]


FILE_TYPES = (".exe", ".dll", ".ini", ".conf")


def sandbox(game):
    """a folder for one run: the game's data by junction, programs and settings as copies, so runs can't
    touch the player's saves, settings and records, or each other's"""
    box = tempfile.mkdtemp(prefix="mmtest-")
    for n in os.listdir(game):
        p = os.path.join(game, n)
        if os.path.isdir(p): _winapi.CreateJunction(p, os.path.join(box, n))
        elif n.lower().endswith(FILE_TYPES): shutil.copy2(p, box)
    return box


def remove_box(box):
    for n in os.listdir(box):             # junctions first, and only the links: never what they point to
        p = os.path.join(box, n)
        if os.path.isdir(p): os.rmdir(p)
    shutil.rmtree(box, ignore_errors=True)


class Game:
    """speed: the game's clock runs this many times as fast (MMCDA_SPEED); several Games may run at once"""
    def __init__(self, folder, exe="MotorMsh_dbg.exe", env=None, desktop="MotorMashTest", speed=1, ini=()):
        self.folder = folder = sandbox(os.path.abspath(folder))
        if os.environ.get("MMTEST_DLL"): shutil.copy2(os.environ["MMTEST_DLL"], os.path.join(folder, "MMCDA.dll"))   # try a build without installing it
        for sec, k, v in ini: k32.WritePrivateProfileStringW(sec, k, str(v), os.path.join(folder, "mmcda.ini"))
        self.log = os.path.join(folder, "mmcda.log"); self.start = 0
        self.crash = os.path.join(folder, "crash.txt")
        self.keys = os.path.join(folder, "testkeys.txt")
        e = dict(os.environ, MMCDA_LOG="1", MMCDA_NOINTRO="1", MMCDA_VRMODE="0", MMCDA_MUTE="1", MMCDA_WINDOWED="1",
                 MMCDA_EXCLUSIVE="off", MMCDA_RENDER="vulkan", MMCDA_TESTKEYS=self.keys, MMCDA_HOME=folder,
                 MMCDA_MULTI="1", MMCDA_TESTMEM="1", MMCDA_SPEED=str(speed))
        if desktop == "Default": e["MMCDA_SHOWTEST"] = "1"            # on the user's own desktop, only when they ask to see it
        e.pop("MMCDA_TRACK", None); e.update(env or {})
        block = ctypes.create_unicode_buffer("".join("%s=%s\0" % kv for kv in sorted(e.items())) + "\0")
        self.desk = u32.CreateDesktopW(desktop, None, None, 0, 0x10000000, None)
        si = STARTUPINFO(); si.cb = ctypes.sizeof(si); si.desktop = "winsta0\\" + desktop
        if desktop == "Default": si.flags = 1; si.show = 4            # shown, but without taking the keyboard
        pi = PROCINFO()
        cmd = ctypes.create_unicode_buffer('"%s"' % os.path.join(folder, exe))
        if not k32.CreateProcessW(None, cmd, None, None, False, 0x400, block, folder, ctypes.byref(si), ctypes.byref(pi)):
            raise OSError("could not start the game: %d" % ctypes.get_last_error())
        self.pid, self.h = pi.pid, pi.process
        self.mem = mmap.mmap(-1, 16 + 4 * 40000, tagname="MMTEST-%d" % self.pid)

    ended = 0

    def ticks(self): return struct.unpack_from("<i", self.mem, 4)[0]          # steps since the start
    def race_ticks(self): return struct.unpack_from("<i", self.mem, 8)[0]     # steps of this race

    def hashes(self):
        """a fingerprint of every car's place for each step of this race"""
        return list(struct.unpack_from("<%dI" % min(self.ended or self.race_ticks(), 40000), self.mem, 16))

    def wait(self, secs, race=False):
        """game time: 30 steps a second, however fast it runs; False if the game goes away or hangs"""
        f = self.race_ticks if race else self.ticks
        end = f() + int(secs * 30.3); last = f(); t = time.time()
        while True:
            now = f()
            if now < last: self.ended = last; return True          # the race ended first (wait for it: race=True)
            if now >= end: return True
            if now != last: last = now; t = time.time()
            if not self.alive() or time.time() - t > 20: return False
            time.sleep(0.005)
        return True

    def alive(self): return k32.WaitForSingleObject(W.HANDLE(self.h), 0) == 0x102

    def read(self, a):
        v = ctypes.c_int(); n = ctypes.c_size_t()
        return v.value if k32.ReadProcessMemory(W.HANDLE(self.h), ctypes.c_void_p(a), ctypes.byref(v), 4, ctypes.byref(n)) else None

    def write(self, a, x):
        v = ctypes.c_int(x); n = ctypes.c_size_t()
        return bool(k32.WriteProcessMemory(W.HANDLE(self.h), ctypes.c_void_p(a), ctypes.byref(v), 4, ctypes.byref(n)))

    def menu(self, wait=20):
        """past the title screen to the main menu"""
        t = time.time()
        while time.time() - t < wait and self.alive():
            if self.read(0x5072F4) == 1 and self.read(0x5050D8) >= 60: break
            time.sleep(0.005)
        self.press("ENTER")
        while time.time() - t < wait and self.alive():
            self.wait(0.5)
            if self.read(0x5072F4) == 23: self.press("ENTER")         # which controller player 1 uses
            if self.read(0x5072F4) == 2: return self.wait(0.5)
        return False

    def press(self, *names):
        tmp = self.keys + ".new"
        with open(tmp, "w") as f: f.write(" ".join("%X" % KEYS.get(x, x) for x in names))
        t = time.time()
        while os.path.exists(self.keys) and time.time() - t < 3: time.sleep(0.02)
        os.replace(tmp, self.keys)

    def newlog(self):
        with open(self.log, "rb") as f: f.seek(self.start); return f.read().decode("latin1")

    def shot(self, out):
        src = os.path.join(self.folder, "vkshot.bmp")
        struct.pack_into("<i", self.mem, 12, 1); time.sleep(0.2)          # every picture drawn from here
        if os.path.exists(src): os.remove(src)
        open(os.path.join(self.folder, "vkshot.req"), "w").close()
        for _ in range(60):
            time.sleep(0.1)
            if os.path.exists(src): time.sleep(0.2); shutil.move(src, out); return True
        return False

    def race(self, gtype, wait=75):
        """from start-up into a race of this game type; True once it runs"""
        t = time.time()
        if not self.menu(): return False
        while time.time() - t < wait and self.alive():
            if self.race_ticks() > 5: return True
            self.write(0x43F36C, gtype); self.press("ENTER"); self.wait(0.8)
        return False

    def crashed(self): return os.path.exists(self.crash)

    def close(self):
        k32.TerminateProcess(W.HANDLE(self.h), 0); k32.WaitForSingleObject(W.HANDLE(self.h), 5000)
        u32.CloseDesktop(ctypes.c_void_p(self.desk)); self.mem.close()
        time.sleep(0.3); remove_box(self.folder)


def run(folder, gtype, secs, env, speed, shot=None):
    g = Game(folder, env=env, speed=speed); t0 = time.time()
    try:
        ok = g.race(gtype); t = time.time()
        ok = ok and g.wait(secs, race=True)
        if shot and g.alive(): g.shot(shot)
        h = g.hashes()
        print("type %d %-22s" % (gtype, " ".join("%s=%s" % kv for kv in env.items())), "ok  " if ok else "FAIL", "| ended early" if g.ended else "| cars %d" % g.read(0x634C00),
              "| %d race steps in %.0f s" % (len(h), time.time() - t), "| total %.0f s" % (time.time() - t0),
              "| alive" if g.alive() else "| GONE", "| crash record" if g.crashed() else "", flush=True)
        return ok, h
    finally: g.close()


if __name__ == "__main__":
    a = sys.argv[1:]; env = {}; shot = None; speed, jobs = 10.0, 1
    while "--env" in a: i = a.index("--env"); kv = a[i + 1].split("=", 1); env[kv[0]] = kv[1]; del a[i:i + 2]
    if "--shot" in a: i = a.index("--shot"); shot = a[i + 1]; del a[i:i + 2]
    if "--speed" in a: i = a.index("--speed"); speed = float(a[i + 1]); del a[i:i + 2]
    if "--jobs" in a: i = a.index("--jobs"); jobs = int(a[i + 1]); del a[i:i + 2]
    same = "--same" in a
    if same: a.remove("--same")
    types = [int(x) for x in a[2].split(",") for _ in range(1 + same)]; secs = float(a[3]) if len(a) > 3 else 60
    with ThreadPoolExecutor(jobs) as ex:
        r = list(ex.map(lambda t: run(a[0], t, secs, env, speed, shot), types))
    for i in range(0, len(types) if same else 0, 2):
        h, j = r[i][1], r[i + 1][1]; n = min(len(h), len(j))
        d = next((k for k in range(n) if h[k] != j[k]), None)
        print("type %d: two runs" % types[i], "the same for all %d steps" % n if d is None else "differ from step %d" % d)
    sys.exit(0 if all(ok for ok, _ in r) else 1)
