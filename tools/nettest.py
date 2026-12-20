"""Online play on one PC: a host and 1-3 other copies of the game race each other over 127.0.0.1, each driven by a
made-up player, and every step of the race must be the same on all of them (see gametest.py, tools/mmcda/net.h).

  python -I nettest.py <game folder> [--type 1] [--players 2] [--secs 60] [--speed 1] [--lag ms,jitter,loss%]
                       [--renders vulkan,original] [--quit client|host] [--races 1]
"""
import argparse, ctypes, os, struct, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gametest import Game

READY, STATE, HUMANS, TYPE, PAGE, MENU = 0x54AECC, 0x454C20, 0x43F214, 0x43F36C, 0x5072F4, 0x43F1EC


def until(f, secs=20):
    t = time.time()
    while time.time() - t < secs:
        if f(): return True
        time.sleep(0.02)
    return False


def ini(a, port, i):
    v = [("online", "port", port), ("online", "name", "P%d" % (i + 1))]
    if a.odd and i == 1: v += [(*kv.split("=")[0].split("."), kv.split("=")[1]) for kv in a.odd.split(",")]
    if a.show:                                                       # side by side on the screen
        sw, sh = ctypes.windll.user32.GetSystemMetrics(0), ctypes.windll.user32.GetSystemMetrics(1)
        cols = 2; rows = (a.players + 1) // 2; w = min(sw // cols - 24, (sh // rows - 90) * 4 // 3)
        v += [("display", k, x) for k, x in (("window_x", 8 + (i % cols) * (sw // cols)), ("window_y", 8 + (i // cols) * (sh // rows)), ("window_w", w), ("window_h", w * 3 // 4))]
    return v


def start(folder, a, port):
    rend = a.renders.split(","); games = []
    for i in range(a.players):
        env = {"MMCDA_NETBIND": "127.0.0.1", "MMCDA_NETTEST": "host" if i == 0 else "join:127.0.0.1:%d" % port,
               "MMCDA_NETBOT": str(i + 1), "MMCDA_RENDER": rend[i % len(rend)]}
        if a.lag: env["MMCDA_NETLAG"] = a.lag
        g = Game(folder, env=env, speed=a.speed, desktop="Default" if a.show else "MotorMashTest", ini=ini(a, port, i)); games.append(g)
    return games


def to_race(games, gtype):
    """everybody from the main menu into the race"""
    h = games[0]
    if not until(lambda: h.read(STATE) == 2 and h.read(HUMANS) == len(games) and all(g.read(STATE) == 4 for g in games[1:]), 30):
        return "not all joined: states %s, humans %s" % ([g.read(STATE) for g in games], h.read(HUMANS))
    h.write(TYPE, gtype); t = time.time()
    while time.time() - t < 25 and h.read(READY) != 3:
        for g in games[1:]:
            if g.read(READY) == 2: g.press("ENTER")
        time.sleep(0.5)
    if h.read(READY) != 3: return "not ready: %s" % [g.read(READY) for g in games]
    t = time.time()
    while time.time() - t < 25 and h.read(STATE) != 0: h.press("ENTER"); time.sleep(0.6)
    if not until(lambda: all(g.race_ticks() > 5 for g in games), 40): return "no race: ticks %s" % [g.race_ticks() for g in games]


def drive(games, secs):
    """let them race this long; races that finish first (Knockout, Team Play) are fine"""
    end = games[0].race_ticks() + int(secs * 30.3); last = [g.race_ticks() for g in games]; t = time.time()
    for g in games: g.ended = 0
    while not all(g.ended for g in games):
        for i, g in enumerate(games):
            now = g.race_ticks()
            if now < last[i] and not g.ended: g.ended = last[i]
            if now != last[i]: last[i] = now; t = time.time()
        if max(last) >= end or time.time() - t > 20 or not all(g.alive() for g in games): return
        time.sleep(0.003)


def compare(games):
    H = [g.hashes() for g in games]; n = min(len(h) for h in H)
    return n, next((k for k in range(n) if len({h[k] for h in H}) > 1), None)


def main():
    p = argparse.ArgumentParser(); p.add_argument("folder")
    p.add_argument("--type", type=int, default=1); p.add_argument("--players", type=int, default=2); p.add_argument("--secs", type=float, default=60)
    p.add_argument("--speed", type=float, default=1); p.add_argument("--lag"); p.add_argument("--renders", default="vulkan")
    p.add_argument("--show", action="store_true", help="on the desktop, side by side"); p.add_argument("--quit"); p.add_argument("--odd", help="settings of the second one: race.cars=4,car.lean=30,..."); p.add_argument("--races", type=int, default=1); p.add_argument("--port", type=int, default=20100); p.add_argument("--log", action="store_true")
    a = p.parse_args(); games = start(a.folder, a, a.port); ok = True
    try:
        for g in games: g.menu()
        for r in range(a.races):
            err = to_race(games, a.type)
            if err: print("FAIL", err); ok = False; break
            t0 = time.time()
            drive(games, a.secs / (2 if a.quit else 1))
            if a.quit:
                n, d = compare(games); print("before leaving: %d steps," % n, "same" if d is None else "differ at %d" % d)
                gone = games.pop(0 if a.quit == "host" else 1); gone.close()
                left = games[0]; was = left.race_ticks(); time.sleep(10); left.wait(a.secs / 2, race=True)
                print("after leaving: %d more steps, alive %s" % ((left.ended or left.race_ticks()) - was, [g.alive() for g in games]))
            time.sleep(0.3); n, d = compare(games)
            print("race %d type %d: %d steps in %.0f s," % (r + 1, a.type, n, time.time() - t0), "SAME" if d is None else "DIFFER at step %d" % d, "| crash" if any(g.crashed() for g in games) else "")
            ok = ok and d is None and n > 100 and all(g.alive() for g in games)
            if r + 1 < a.races:                                        # out through the pause menu, then again
                games[0].press("ESC", "DOWN", "ENTER"); until(lambda: all(g.read(MENU) == 1 for g in games), 20); time.sleep(1)
                until(lambda: (games[0].read(PAGE) == 2 or games[0].press("ENTER") or time.sleep(.5)) and games[0].read(STATE) == 2, 20)
                until(lambda: all(g.read(PAGE) == 2 or g.press("ENTER") or time.sleep(.5) for g in games), 20)
        for i, g in enumerate(games):
            L = [x for x in g.newlog().splitlines() if x.startswith("net:")]
            for x in (L if a.log or not ok else [x for x in L if "over after" in x or "STEP" in x or "delay" in x]): print("  %d %s" % (i, x))
    finally:
        for g in games: g.close()
    return 0 if ok else 1


if __name__ == "__main__": sys.exit(main())
