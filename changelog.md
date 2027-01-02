# v1.1.0-Laplace-Beta

First public beta of Laplace, a fork of [APT](https://github.com/aliakigreque/APT) v1.1.0 by aliaky. Everything below is
new or changed compared with APT v1.1.0. The older entries are APT's own.

### New ways to route
- **Any TPS**: built-in TPS bypass below, above and between the usual values (143.98, 360.5...). It steps aside if another mod already changed the game's TPS. APT's own setup is 240 TPS.
- **Long search**: for levels the normal search can't finish. It works for hours in the background while you play, and saves its progress so it can go on later.
- **Swift clicks**: several presses inside one tick, only where nothing else gets through. Up to 3 presses per tick by default, 5 at most.
- **Click limits**: the most clicks per second, per tick, and the highest rate of 5 or more in a row, for each player. They are hard limits: the bot never clicks faster, even when it is stuck. The defaults (16, 3 and 48) are the rules of the Impossible Levels List.
- **Death gimmicks**: levels that need a death first are solved in two phases, setup and run.

### How the route looks
- **Find secret ways**: for level creators. Once the bot has a route, it tries other clicks all along it and lists where the player can skip portals or fly outside of the level and still get back. Takes the place of Anti-secret-way.
- **Anti-secret-way** (on by default): takes every speed and game mode portal, flies between two obstacles instead of around them, does not squeeze through rows of spikes, and in two player parts sends each player down their own path. In two player parts, flying past a game mode, size, speed or gravity portal counts as dead in every search, unless the player already is in the state it sets. The rest is relaxed where the bot finds no other way.
- **Fewer micro-clicks**: wave parts are flown again with the fewest and longest clicks, in live play too.
- **Center clicks**: moves every click toward the middle of its safe window, in live play too.
- **Human clicks**: smoother flying and a calmer click rhythm.
- (i) buttons in the menu explain these options.

### Simulator closer to the game
- While a mirror portal flips the screen, a landing cube snaps to where the blocks are drawn.
- When a wave dual ends, player 1 takes over the angle of player 2, which decides when a tilted portal is touched.
- Saws stretched taller than wide are deadly at their sides.
- End triggers without the instant option: something can still hit the player in the second after them.
- Triggers that fire on death, items and timers kept between attempts, and more 2.2091 cases.

### Speed
- Level loading, collisions, triggers, state copies and threading reworked, and the Windows build is optimized with a recorded profile (PGO).

### Known issues
- Some routes still die in the real game: before the fixes above, 28 of 708 test routes did every time. 11 of those causes are fixed.
- Anti-secret-way does not catch every secret way.
- Hard two player levels can take longer than with Anti-secret-way off.

# v1.1.0
- Updated for Geometry Dash 2.2091 and Geode 6.1.0 (2.2081 is no longer supported).
- Levels fixed : Orbit (kinda), harvester, Sawdust and more.
- The simulator follows the 2.2091 changes: timers that ignore time warp, timers with a speed other than 1, and group parents.
- Simulator fixes: optimized objects, linked objects of area and advanced follow triggers, player groups, and the start camera rules of an attempt.
- The new start options of 2.209 (vertical speed, start group, mirror, free mode, player 2 group) and the spawn limit are simulated.
- Start positions: the bot, the search and the recordings start from the start position the game uses (a start position switcher works too).

# v1.0.1
- Level fixed : LIMBO, flamewall, Pixelated Kisses, forest of spikes, bell, green bullet, mystic and more.
- The search can now detect far counters that turn obstacle on.
- When obstacles block the way, the search now follow the trigger chain and finds the one that toggles them.
- Item comparison triggers that open the way are now treated as goals
- toggle orbs that deletes obstacles are now found way beforehand.
- various research rules fixed : a portal judged mortal is now priorised if required, speed and gamemode portals are now tried 4 times max, falling into the void is only allowed at the very end of a level with no end trigger, and parts of a level played to the left no longer count as being stuck.
- Creation of "decision zones" when keys, clicks orbs, etc, decide the outcome of a part, the game waits to find the good result before resuming. also added a longer wait time before those kind of zones.
- move triggers are now shared between states that only differ by an item or a counter. for better performance.
- various debug improvements.

# v1.0.0

- First release.
