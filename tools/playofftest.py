"""League play-offs, on a hidden desktop: python tools/playofftest.py [dll] [renderer]
Puts points and the page after the season into the menus, races the play-off and shows who lost or won by it."""
import os, sys, time
from concurrent.futures import ThreadPoolExecutor
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import gametest as G
H = os.path.dirname(os.path.abspath(__file__))
if len(sys.argv) > 1: os.environ["MMTEST_DLL"] = os.path.abspath(sys.argv[1])
REND = sys.argv[2] if len(sys.argv) > 2 else "vulkan"
SET, PAGE, STEP, AFTER, ORDER, PLAYING = 0x43F1F0, 0x5072F4, 0x5050D8, 0x5072D4, 0x507260, 0x5072A8
def ints(g, a, n): return [g.read(a + 4 * i) for i in range(n)]
CASES = [("bottom, two", 14, [10, 30, 20, 10], 1), ("bottom, three", 14, [10, 10, 30, 10], 1), ("relegated, two", 16, [10, 30, 10, 20], 1),
         ("bottom, player wins", 14, [10, 30, 20, 10], 0), ("top, two", 13, [30, 30, 20, 10], 1), ("no tie", 14, [8, 30, 20, 10], 1)]
def one(a):
    i, (name, after, points, lose) = a; out = [name]
    g = G.Game(os.path.join(H, "..", "game"), desktop="MMPO%d" % i, speed=8, env={"MMCDA_RENDER": REND})
    try:
        if not g.menu(): return name + ": no menu"
        for k in range(4): g.write(SET + 0xAC + 16 * 3 + 4 * k, points[k])
        g.write(SET + 0x17C, 3); g.write(SET + 0x180, 2); g.write(SET + 0x18C, 3 if after in (14, 15) else 7); g.write(SET + 0x24, 1)
        g.write(AFTER, after); g.write(STEP, 0); g.write(PAGE, 11); g.wait(1)
        out.append("kind %d order %s" % (g.read(SET + 0x1CC), ints(g, ORDER, 4)))
        if not g.read(SET + 0x1CC): return "; ".join(out)
        t = time.time()
        while g.race_ticks() < 5 and time.time() - t < 60 and g.alive():
            if g.read(PAGE) == 11: g.press("ENTER")
            g.wait(0.8)
        n = g.read(0x634C00); out.append("%d cars, %d players, racing %s" % (n, g.read(0x634C24), ints(g, PLAYING, 4)))
        g.wait(8, race=True)
        for c in list(range(1, n)) + [0] if lose else range(n):     # everybody home, the player first or last
            if c == 0 and not lose: g.write(0x632DA0 + 0x414, 50)
            g.write(0x632DA0 + 0x460 * c + 0x418, 1); g.wait(0.7, race=True)
        out.append("places %s" % [g.read(0x632DA0 + 0x460 * c + 0x41C) for c in range(4)])
        t = time.time()
        while time.time() - t < 40 and g.alive() and g.read(SET + 0x1CC): g.wait(0.2)
        g.wait(1)
        out.append("points %s order %s page %d after %d" % (ints(g, SET + 0xAC + 48, 4), ints(g, ORDER, 4), g.read(PAGE), g.read(AFTER)))
        g.press("ENTER"); g.wait(1); out.append("then page %d, round %d" % (g.read(PAGE), g.read(SET + 0x18C)))
        out += [l.split("rules: ")[1] for l in g.newlog().splitlines() if "play-off" in l]
        return "; ".join(out) + (" CRASH" if g.crashed() else "")
    finally: g.close()
def bytes12(g): return [g.read(SET + 0x200 + (i & ~3)) >> 8 * (i & 3) & 255 for i in range(12)]
def divisions(seasons=40):
    """a league of three divisions, season after season: the player wins, loses or stays; are the lists right?"""
    import random
    rnd = random.Random(5); g = G.Game(os.path.join(H, "..", "game"), desktop="MMPOd", speed=8, env={"MMCDA_RENDER": REND}); bad = 0
    try:
        if not g.menu(): return "divisions: no menu"
        me = 7; div = 3; g.write(SET + 0x17C, 3); g.write(SET + 0x180, 3); g.write(SET + 0x24, 1); g.write(0x507320, 0); g.write(SET + 0x18C, 0)
        for i, c in enumerate([me, 0, 1, 2]): g.write(SET + 0x7C + 4 * i, c); g.write(SET + 0x3C + 4 * i, c)
        for n in range(seasons):
            g.write(STEP, 0); g.write(PAGE, 10); g.wait(0.4)
            cup = ints(g, SET + 0x7C, 4); d = bytes12(g); cnt = [sum(1 for c in range(12) if c != me and d[c] == k) for k in (1, 2, 3)]
            if cup[0] != me or len(set(cup)) < 4 or cnt != [3 if k == div else 4 for k in (1, 2, 3)]:
                bad += 1
                if bad < 4: print("   season", n, "division", div, "characters", cup, "lists", d)
            was = div; div = rnd.choice([max(1, div - 1), div, min(3, div + 1)])
            pts = [20, 30, 25, 10]; rnd.shuffle(pts)
            if div < was: pts[0] = 40
            elif div > was: pts[0] = 1
            else:
                pts[0] = 20; pts[1:] = rnd.sample([30, 25, 10], 3)
            for k in range(4): g.write(SET + 0xAC + 48 + 4 * k, pts[k])
            g.write(0x507320, was); g.write(SET + 0x18C, (3 - div) * 6); g.write(PAGE, 2); g.write(STEP, 0); g.wait(0.2)
        return "divisions: %d of %d seasons with wrong lists%s" % (bad, seasons, " CRASH" if g.crashed() else "")
    finally: g.close()
if __name__ == "__main__":
    print(divisions(), flush=True)
    with ThreadPoolExecutor(3) as ex:
        for r in ex.map(one, enumerate(CASES)): print(r, flush=True)
