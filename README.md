<p align="center">
  <img src="logo.png" width="120" alt="betterPracticeMode logo">
</p>

<h1 align="center">betterPracticeMode</h1>

<p align="center">
  Trackmania-style checkpoints for Geometry Dash practice mode.<br>
  Respawn a few seconds <b>before</b> your checkpoint and ride your own ghost back in.
</p>

<p align="center">
  <img src="https://img.shields.io/badge/Geometry%20Dash-2.2091-blue" alt="GD 2.2091">
  <img src="https://img.shields.io/badge/Geode-v6.0.0-purple" alt="Geode v6.0.0">
</p>

---

## Why

A normal practice checkpoint drops you in the middle of a section, often with no speed and no rhythm. You end up practicing a respawn that never happens in a real run.

With a **purple checkpoint** you re-enter the section the way you'd reach it in a run: a ghost replays your own inputs from a few seconds earlier, then hands control back exactly at the checkpoint, with the real momentum.

## How it works

1. Enter practice mode and play as usual.
2. Press **C** (or tap the purple button next to the checkpoint buttons) to place a **purple checkpoint**.
3. When you die, you don't spawn on it: you spawn **N seconds before** it (default 5s).
4. A ghost replays the inputs you made in those N seconds. Your clicks are ignored while it plays.
5. When the ghost reaches the purple checkpoint, you're in control.

Green checkpoints keep working as usual, and you can mix the two freely.

### Details

- **Exact timing:** inputs are recorded on GD's physics ticks, so the ghost presses on the same tick you did.
- **No drift:** during the ghost the player's physics position is re-synced several times a second, so even dense inputs (ship spam, wave) stay on your original path.
- **Seamless handover:** at the checkpoint the player is set to the exact state it had when you placed it.
- **Input buffer:** if you hold during the ghost you get a hold on your first frame in control; if you click in the last few frames of the ghost you get a click.
- **The ghost can't die:** if it ever drifts into a hazard, it passes through and gets corrected at the checkpoint.

## Settings

Open them from the **gear button with the purple diamond** in the pause menu, or from the Geode mod list.

| Setting | Default | What it does |
|---|---|---|
| Place purple checkpoint | `C` | Keybind for placing a purple checkpoint |
| Ghost lead-in (seconds) | `5` | How long before the checkpoint the ghost starts. `0` = plain respawn, no ghost |
| Checkpoint color | `#AA3CFF` | Outline color of purple checkpoints and their buttons |
| Input buffer (frames) | `5` | How late during the ghost a click still counts as a click on your first frame |

The on-screen purple button follows the position, size and opacity of GD's own checkpoint buttons, including the ones set in the UI options.

## Install

1. Install [Geode](https://geode-sdk.org) for Geometry Dash 2.2091.
2. Download `gpicchio.betterpracticemode.geode` from the [Releases](../../releases) page.
3. Put it in your `Geometry Dash/geode/mods` folder.
4. Restart the game.

The mod depends on **Node IDs** (`geode.node-ids`), which Geode installs automatically.

## Build from source

You need the [Geode SDK](https://docs.geode-sdk.org/getting-started/sdk) and CLI.

**Windows** (Visual Studio Build Tools + clang-cl):

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl
cmake --build build
```

Run it from a Visual Studio developer shell. The build installs the mod into your Geode profile automatically.

**Other platforms:** push to GitHub and the included workflow (`.github/workflows/build.yml`) builds Windows, macOS, iOS and Android.

## Known limitations

- Purple checkpoints only exist in practice mode.
- With very long lead-ins (10s and up) the ghost start can be off by a fraction of a second, because fewer hidden snapshots are kept to save memory.
- Holding a button *continuously* from before death until the end of the ghost doesn't carry over as a hold; press again during the ghost.

## License

All rights reserved unless a license file says otherwise.
