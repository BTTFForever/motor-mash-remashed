# Online play: how the 1998 game does it, and a plan for today (2026-12-20)

Status (2026-12-20): stages A (LAN) and B (direct address) are built: `tools/mmcda/net.h` (network, race), `netui.h`
(screens), `tools/nettest.py` (tests). Room codes (C) are left for later: they need a server. Found on the way:

- Knockout differed between renderers because its rules use each car's place on the screen. `rules.h` now works that out
  the same way for everybody; Knockout and Team Play use the original shared camera only.
- `[race] cars=4` left out the six-car code, which works out bumps slightly differently: now always installed, the setting
  is only the number of cars. Online the host's cars, extra characters, speed and lean are used.
- Six cars in Knockout and Team Play: the races run but never end. Points (0x420192) exist for 2, 3 or 4 cars only, teams
  are two fixed pairs (0x634C7C..88), the Knockout order (0x4228BF) stops at 4 and the portraits don't fit.
- Online races use four cars in every mode for now (`NET_CARS` in net.h; six ran correctly in Single Race).
- Not tried yet: two different PCs, a real internet connection, a real router (UPnP).

## The original

Found in the code (addresses are the exe's):

- **Transport:** DirectPlay (DPLAYX ordinals 1, 2, 4), behind a Windows dialog: pick a service provider, host or
  join, session and player name (0x4296f0). One host, up to 4 players. The host gives each machine a number 0-3
  (0x54aed8); one machine may have more than one player.
- **Setup:** the menus are shared. Clients send requests (add or remove a player, pick a character), the host applies them
  and sends everyone the whole settings block, 0x218 bytes from 0x43f1f0 (message 4). Before a race clients send their
  lap record and the host sends back the best (messages 9, 10, 11).
- **Racing is lockstep** (0x4126a0). Every step (30 a second) each client sends its players' buttons, waits, and gets
  everybody's buttons back from the host; then every machine computes the whole race itself. No positions are sent.
  Packets are 20 bytes.
- **Its weakness:** it sends and then waits for the answer inside the same step, so a trip there and back longer than 33 ms
  slows the game for everyone, and a lost machine freezes the rest. Fine on a 1998 office network, poor on the internet.

## Why lockstep still fits

Lockstep works only if every machine computes exactly the same race. `tools/gametest.py --same` shows it does: in all six
game types two runs have every car in the same place at every step, for up to two minutes, at any speed, drawn or not.
Known gaps:

- Knockout differs between the Vulkan and the original renderer from step 164 (the other types: only Single Race was
  compared, and it is the same). Find the cause, or ask everyone to use the same renderer.
- The tests had an idle player; they must be repeated with people's input, and between two different PCs.
- Our own additions are not in the original messages: analog steering and throttle, six cars, game speed, custom
  tracks, car handling options. Each must be sent, or fixed to the host's value.

## Plan

1. **Replace DirectPlay** at the six functions that touch it (0x428e10, 0x428f70, 0x4290b0, 0x429230, 0x429280, 0x4296f0)
   with UDP sockets of our own. The game's messages and shared menus stay.
2. **Input delay instead of waiting:** buttons pressed now count a few steps later (2 to 5, from the measured connection),
   so a normal connection never stalls the race. Every packet repeats the last few steps, so one lost packet costs nothing.
   Rollback, as in fighting games, would hide delay better, but needs the whole game state (including Direct3D Retained
   Mode's objects) saved and restored many times a second: not now.
3. **Checks:** same version, track and settings before a race; a fingerprint of the race every second, so two machines that
   come apart are noticed and said, not raced on; a player who drops out is driven by the computer.
4. **Menus in the game's style** instead of the Windows dialog: Host, Join, and a list of games found.

Finding each other, in stages:

| Stage | Works | Needs |
|---|---|---|
| A. LAN | games on the network appear by themselves | nothing |
| B. Direct | type the host's address; the router is asked to open the port (UPnP), else by hand | a router that allows it |
| C. Room code | host gets a short code, friends type it; works behind any router | a small server, run and paid for by someone |

Virtual LANs (Tailscale, ZeroTier, Radmin) make stage A or B work over the internet with no server.

**Privacy:** in A and B players see each other's network address. With a relay (C) they don't. No accounts, and no names
but the one typed in.

## Testing

Two to four copies on one PC (`MMCDA_MULTI`), each in its own folder, on the hidden desktop, with made-up delay and packet
loss, comparing fingerprints at every step.
