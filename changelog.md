# v1.1.0-Laplace-Carmine.1

Everything new since v1.1.0-Laplace-Carmine.

### Carmine Bullet
- The **long search** now routes **Carmine Bullet** (142419754, 240 TPS, two players) from scratch in **8m17s on a Ryzen 5 7500F** (9 threads; a second run took 10m44s). It took 27m28s before. Both routes stay within the Impossible Levels List click rules, complete in the simulator, and no secret way was found in them. They were compared with a macro made by a human.

### New
- **Find secret ways** works differently: once the bot has a route, it tries other clicks all along it and lists where a player can skip portals or fly outside of the level and still get back. Each one is replayed before it is listed. It finishes wherever the normal search does.
- While a route plays, **every secret way found is shown next to it**, each with its own colored player, trail and the percent where it starts. It appears 3 seconds before its way starts and goes when it is back on the route, or a second after it has clearly left the level.

### How the route looks
- **Anti-secret-way** notices more: portals flown past within a few ticks, players who fly above or below the structure where single blocks stick out of it, who leave a corridor right after the portal that leads into it, portals in moving structures that overtake a player, green gravity portals, waves that leave an empty lane behind, tunnels flown around, and two players in one corridor where the level has one for each.

### Searching
- **The long search is faster**: narrow and wide tries, near to the wall and far from it, now get the same share of the work. Before, a few huge ones took most of it.
- Searches need up to 1.4 times fewer instructions for each simulated tick, large levels load in about half the time, and the long search needs less memory.
- A search that goes on from a fixed part counts the clicks before it: the click limits hold where the two meet.
- The long search reads the level's persistent items and timers itself before starting, and starts over (keeping the old file) when a saved search was made for different ones.

### Live mode, macros and menus
- Corrections from the real game are applied by the game thread, and a stop or restart is never lost. This could leave a button held or spoil the next attempt.
- Changing the TPS while the bot runs stops it.
- A macro without inputs no longer crashes the menu, and an edited macro keeps its setup attempt and seed.
- Menu rows no longer overlap.

# v1.1.0-Laplace-Carmine

Everything new since v1.1.0-Laplace-Beta.

### Carmine Bullet
- The **long search** routed **Carmine Bullet** (142419754, 240 TPS, two players) from scratch in **27m28s on a Ryzen 5 7500F** (12 threads). The route stays within the Impossible Levels List click rules and completes in the simulator. It still uses secret ways in a few places, such as 35-38% and 84-85%.

### New
- **Find secret ways**: for level creators. The opposite of Anti-secret-way, which it turns off: the bot tries to skip portals and to leave the intended way, then lists the parts where it got away with it. The (i) button shows the last result.
- **Click limits**: the most clicks per second, per tick, and the highest rate of 5 or more in a row, for each player. They are hard limits: the bot never clicks faster, even when it is stuck. The defaults (16, 3 and 48) are the rules of the Impossible Levels List.
- **Android (experimental)**: the file also holds a 64-bit Android version with its own touch menu and a floating button. It was not tested on a phone yet.
- **The route in the level**: F4 and the long search draw the route they are working on, not only F2.

### Searching
- **Long search**: a second search takes over where the first one is stuck. It plans the two players of a dual one after the other, learns dead ends, gets through gates that need a set of orbs and tries several timings for speed changes.
- The normal search uses it too when it is stuck.
- The long search shows its best percentage while it works, and waits in the background on phones.

### How the route looks
- **Anti-secret-way** is stricter: in two player parts, flying past a game mode, size, speed or gravity portal counts as dead in every search, unless a wall is in between or the player already is in the state it sets. In one player parts this is relaxed where the bot finds no other way.
- It also notices teleports that lead past the level, and a shortcut that finishes first no longer wins over the level itself.
- **Fewer micro-clicks** in open wave parts, and better centering in narrow ones.
- Cleaning up the clicks shows its real progress.

### Simulator closer to the game
- Hitboxes of portals and spikes that are scaled, flipped or turned, also by triggers and by enter effects.
- The 0.1 and 0.2 second windows after a gravity flip or game mode change last one tick longer, as in the game.
- Area triggers with ease out and bounce easing, more than 256 groups moving at once, and moves combined with rotations.
- Stacked slopes, teleports fired by a spawn with a remap, and the random values of live play.

### Known issues
- Some routes still die in the real game.
- Anti-secret-way does not catch every secret way: a player can still leave the structure and fly past portals behind its walls, or share one corridor with the other player. Find secret ways misses the same places, so finding nothing is no proof that there is none.
- Hard two player levels can take longer than with Anti-secret-way off.

# v1.1.0-Laplace-Beta

First public beta of Laplace, a fork of [APT](https://github.com/aliakigreque/APT) v1.1.0 by aliaky. Everything below is
new or changed compared with APT v1.1.0. The older entries are APT's own.

### New ways to route
- **Any TPS**: built-in TPS bypass below, above and between the usual values (143.98, 360.5...). It steps aside if another mod already changed the game's TPS. APT's own setup is 240 TPS.
- **Long search**: for levels the normal search can't finish. It works for hours in the background while you play, and saves its progress so it can go on later.
- **Swift clicks**: several presses inside one tick, only where nothing else gets through. Up to 3 presses per tick by default, 5 at most.
- **Death gimmicks**: levels that need a death first are solved in two phases, setup and run.

### How the route looks
- **Anti-secret-way** (on by default): takes every speed and game mode portal, flies between two obstacles instead of around them, does not squeeze through rows of spikes, and in two player parts sends each player down their own path. These are preferences: the bot relaxes them where it finds no other way.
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
