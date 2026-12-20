"""Run the game for automated tests without touching the desktop: it gets a Windows desktop of its own
(so it never takes the focus or the keyboard), muted sound, and key presses written to a file that
MMCDA.dll reads (MMCDA_TESTKEYS). Used as a module, or:

  python -I gametest.py <game folder> race <type> [seconds] [--shot out.bmp] [--env NAME=value ...]

<type>: the front end's game type (0 Practice, 1 Single Race, 3 League, 4 Knockout, 5 Team Play).
Set.ini is put back afterwards. Screenshots are the Vulkan renderer's own (vkshot.req).
"""
import ctypes, ctypes.wintypes as W, os, shutil, sys, tempfile, time

k32 = ctypes.WinDLL("kernel32", use_last_error=True); u32 = ctypes.WinDLL("user32", use_last_error=True)
u32.CreateDesktopW.restype = ctypes.c_void_p
k32.OpenProcess.restype = ctypes.c_void_p
KEYS = {"ENTER": 0x1C, "ESC": 0x01, "UP": 0xC8, "DOWN": 0xD0, "LEFT": 0xCB, "RIGHT": 0xCD, "SPACE": 0x39}


class STARTUPINFO(ctypes.Structure):
    _fields_ = [("cb", W.DWORD), ("res", W.LPWSTR), ("desktop", W.LPWSTR), ("title", W.LPWSTR)] + \
               [(n, W.DWORD) for n in ("x", "y", "cx", "cy", "cc", "cr", "fill", "flags")] + \
               [("show", W.WORD), ("res2", W.WORD), ("res3", ctypes.c_void_p), ("i", W.HANDLE), ("o", W.HANDLE), ("e", W.HANDLE)]


class PROCINFO(ctypes.Structure):
    _fields_ = [("process", W.HANDLE), ("thread", W.HANDLE), ("pid", W.DWORD), ("tid", W.DWORD)]


class Game:
    def __init__(self, folder, exe="MotorMsh_dbg.exe", env=None, desktop="MotorMashTest"):
        self.folder = folder
        self.log = os.path.join(folder, "mmcda.log")
        self.start = os.path.getsize(self.log) if os.path.exists(self.log) else 0
        self.crash = os.path.join(folder, "crash.txt")
        self.crash0 = os.path.getsize(self.crash) if os.path.exists(self.crash) else 0
        self.keys = os.path.join(folder, "testkeys-%d-%d.txt" % (os.getpid(), id(self) & 0xFFFF))
        self.bak = os.path.join(tempfile.gettempdir(), "mmtest-Set-%d.ini" % os.getpid())
        self.setini = os.path.join(folder, "Set.ini")
        if os.path.exists(self.setini): shutil.copy2(self.setini, self.bak)
        e = dict(os.environ, MMCDA_LOG="1", MMCDA_NOINTRO="1", MMCDA_VRMODE="0", MMCDA_MUTE="1", MMCDA_WINDOWED="1",
                 MMCDA_EXCLUSIVE="off", MMCDA_RENDER="vulkan", MMCDA_TESTKEYS=self.keys)
        e.pop("MMCDA_TRACK", None); e.update(env or {})
        block = ctypes.create_unicode_buffer("".join("%s=%s\0" % kv for kv in sorted(e.items())) + "\0")
        self.desk = u32.CreateDesktopW(desktop, None, None, 0, 0x10000000, None)
        si = STARTUPINFO(); si.cb = ctypes.sizeof(si); si.desktop = "winsta0\\" + desktop
        pi = PROCINFO()
        cmd = ctypes.create_unicode_buffer('"%s"' % os.path.join(folder, exe))
        if not k32.CreateProcessW(None, cmd, None, None, False, 0x400, block, folder, ctypes.byref(si), ctypes.byref(pi)):
            raise OSError("could not start the game: %d" % ctypes.get_last_error())
        self.pid, self.h = pi.pid, pi.process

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
        while self.read(0x5072F4) != 1 or self.read(0x5050D8) < 60:
            if time.time() - t > wait: return False
            time.sleep(0.05)
        self.press("ENTER")
        t = time.time()
        while time.time() - t < 5:          # a transition page (23) comes between
            time.sleep(0.3)
            if self.read(0x5072F4) == 2 and self.read(0x5050D8) == 1: return True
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
        if os.path.exists(src): os.remove(src)
        open(os.path.join(self.folder, "vkshot.req"), "w").close()
        for _ in range(60):
            time.sleep(0.1)
            if os.path.exists(src): time.sleep(0.2); shutil.move(src, out); return True
        return False

    def race(self, gtype, wait=75):
        """from start-up into a race of this game type; True once it runs"""
        time.sleep(6)
        t = time.time()
        while time.time() - t < wait and self.alive():
            if "tile frames built" in self.newlog(): return True
            self.write(0x43F36C, gtype); self.press("ENTER"); time.sleep(0.8)
        return False

    def crashed(self): return os.path.exists(self.crash) and os.path.getsize(self.crash) != self.crash0

    def close(self):
        k32.TerminateProcess(W.HANDLE(self.h), 0); k32.WaitForSingleObject(W.HANDLE(self.h), 5000)
        u32.CloseDesktop(ctypes.c_void_p(self.desk))
        time.sleep(0.3)
        if os.path.exists(self.bak): shutil.copy2(self.bak, self.setini); os.remove(self.bak)
        if os.path.exists(self.keys): os.remove(self.keys)


if __name__ == "__main__":
    a = sys.argv[1:]; env = {}; shot = None
    while "--env" in a: i = a.index("--env"); kv = a[i + 1].split("=", 1); env[kv[0]] = kv[1]; del a[i:i + 2]
    if "--shot" in a: i = a.index("--shot"); shot = a[i + 1]; del a[i:i + 2]
    g = Game(a[0], env=env)
    try:
        ok = g.race(int(a[2])); t = time.time()
        while ok and g.alive() and time.time() - t < float(a[3] if len(a) > 3 else 20): time.sleep(0.5)
        if shot and g.alive(): print("shot", g.shot(shot))
        print("race", "started" if ok else "NOT REACHED", "| mode", g.read(0x634C20), "type", g.read(0x43F36C), "cars", g.read(0x634C00),
              "|", "alive" if g.alive() else "GONE", "| crash record:", g.crashed())
    finally: g.close()
