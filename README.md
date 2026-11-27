# AI Driver Behaviour

**Beta, no promises.** For F1 25 on Steam with Swofty Launcher 1.7.0 or newer.

How the AI drivers race other cars, how they handle slides and damage, and how hard they push. Works together with **Contact Physics**: this addon is how the AI **drives**, Contact Physics is what happens to a **car** (contact, walls, aero, damage). No setting is in both.

## Settings, in the order of the settings page

**Racing**
- **Intensity:** how hard AI drivers race each other, in one setting. It sets the gap to other cars, when they make room, and how hard they fight for a place. Contact comes from battles (a defender squeezing, an attacker committing into the braking zone), not from cars crowding each other everywhere.

| Intensity | Gap (game 0.35) | Make room (game 0.33) | Battles |
|---|---|---|---|
| Clean | 0.25 | 0.5 | game |
| Hard (default) | 0.15 | 0.7 | attack from 2 car lengths, give up a pass 0.45 s before braking (game 0.67), concede later, leave less room when defending, defend from 25 m (game 18 m) |
| Wild | 0.08 | 0.85 | attack from 2.5 car lengths, commit until 0.3 s before braking, concede much later, squeeze hard, defend from 30 m |
| Custom | the **Custom racing** settings below | | |

- **Drivers differ:** each driver gets their own style, fixed per driver: a hard driver makes room later, attacks from further back, commits longer and concedes later; a calm one races cleaner. Small, Medium and Big set how far apart the drivers are. The room a defender leaves is the same for both cars of a team (the game stores it per car).
- **On street circuits** (Monaco, Baku, Singapore, Jeddah, Las Vegas): Calm (default) races with wider gaps and gives fights up earlier there, for that session only, so battles stop ending in the wall. Clean, Stock or Same as other tracks.
- **Works with Driver Momentum:** that addon scales the defending distance by each driver's form. When it is loaded, this addon leaves the defending distance to it, so the two never stack.

**Slides and spins**
- **AI spins:** one setting for how often AI cars slide and spin. It sets the exit mistakes, how hard they catch a slide, traction control, when they lift off, when they give up, and how fast they react to a slide, together:

| AI spins | Exit mistakes | Steering correction | Traction control | Lift off | Lose the car | Reaction to slides |
|---|---|---|---|---|---|---|
| Stock | game | game | game | game | game (23 deg) | at once (game) |
| Some | more | 75 % | half | later | game (23 deg) | 0.15 s |
| More (default) | more | 75 % | half | much later | sooner (17 deg) | 0.25 s |
| Lots | lots | 50 % | off | much later | much sooner (11 deg) | 0.4 s |
| Custom | the **Custom spins** settings below | | | | | |

- **Lost control:** in a big spin (with Contact Physics 1.2.3 or newer, which sees it) the driver's steering stays put until the car slows down or straightens, then they catch it, so a spin plays out over several turns.
- **Reaction: after a hit:** after a car-to-car hit the AI's steering stays where it was for a moment (0.4 s by default, or 0.2 / 0.6 s, or scaled with the hit: 0.1 s for a nudge up to 1.0 s for a big hit), so the hit can turn the car. The hits come from **Contact Physics** (0.8.0 or newer); without it this does nothing.
- **Custom spins: ...** the six parts of AI spins one by one. Only used when AI spins is Custom.

**Damage**
- **Speed with a damaged car:** how much a damaged AI car slows down.
- **Retiring AI cars:** when an AI car's suspension breaks. Stock = its AI brakes to a stop on the racing line. Pull off sooner = it leaves the line sooner. **Limp on, then pull off** (default) = for 5 s it drives and slides on with no brake and at least half throttle, then it pulls off. Needs Contact Physics (0.9.8 or newer), which tells this addon about the break.

**Pace** was removed in 0.1.7: the AI planned corner speeds from more grip than the car has and hit the barriers on tight tracks such as Monaco. It may come back as a track-aware option.

Intensity, Drivers differ, AI spins, Custom racing, Custom spins and Damage apply after you restart the game (Reaction after a hit and Custom spins: reaction to slides change at once).

## Planned
Making each driver's style follow their ratings (racecraft, awareness, experience, focus), so a driver added by a mod races the way their ratings say. Not built yet.

## Good to know
- Replaces the racecraft, car control and driver variation settings of the old **AI Racing Tweaks** (versions before 0.5.0, now called Contact Physics). Update that one first.
- The "every driver races differently" style is picked from the driver's name in the game database, not from their ratings. A driver keeps the same style in every race.

MIT licence. Made by Kizi. Thanks to Swofty for the launcher and the SDK.
