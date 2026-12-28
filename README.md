
<p align="center">
	<img src="jaffar.png" alt="JaffarPlus" height="80" align="middle">
	&nbsp;&nbsp;
	<picture>
		<source media="(prefers-color-scheme: dark)" srcset="docs/logotype-dark.svg">
		<img src="docs/logotype.svg" alt="JAFFARPLUS" width="370" align="middle">
	</picture>
</p>

<p align="center">
	<strong>JaffarPlus is a high-performance, parallel search engine for producing tool-assisted speedruns (TAS).</strong>
</p>

<p align="center">
	<a href="https://github.com/ToolAssisted-run/jaffarPlus/actions/workflows/make.yml"><img src="https://github.com/ToolAssisted-run/jaffarPlus/actions/workflows/make.yml/badge.svg" alt="Build and Run Tests"></a>
	<a href="https://codecov.io/gh/SergioMartin86/jaffarPlus"><img src="https://codecov.io/gh/SergioMartin86/jaffarPlus/graph/badge.svg?token=B9KMR864ZP" alt="codecov"></a>
	<a href="https://discord.gg/VsKDT9XB6u"><img src="https://img.shields.io/discord/1537060793894314097?logo=discord&logoColor=white&label=discord&color=5865F2" alt="toolAssisted.run on Discord"></a>
</p>

<p align="center">
	<a href="https://github.com/ToolAssisted-run/jaffarPlus"><img src="docs/star.svg" alt="Enjoying JaffarPlus? Give it a star on GitHub" height="28" align="middle"></a>
	<a href="https://github.com/ToolAssisted-run/jaffarPlus"><img src="https://img.shields.io/github/stars/ToolAssisted-run/jaffarPlus?style=for-the-badge&logo=github&label=stars&labelColor=2DB3A6&color=8A63E8" alt="GitHub stars" height="28" align="middle"></a>
</p>

Given an emulation core, a set of allowed inputs, and a reward function, JaffarPlus runs a parallel,
reward-guided breadth-first search over reachable game states. It explores in order of increasing
frame count while prioritizing higher-reward states, so the first winning sequence found is
time-optimal within the explored frontier.

<div align="center">
<table>
  <tr>
    <td align="center" width="380">
      <img src="https://raw.githubusercontent.com/ToolAssisted-run/.github/main/showcase/jaffarplus-pop.webp" width="360" alt="JaffarPlus solving Prince of Persia on DOS (QuickerSDLPoP)" /><br />
      <sub><b>Prince of Persia</b> · DOS (QuickerSDLPoP)</sub>
    </td>
    <td align="center" width="380">
      <img src="https://raw.githubusercontent.com/ToolAssisted-run/.github/main/showcase/jaffarplus-smb.webp" width="360" alt="JaffarPlus searching Super Mario Bros. on NES (QuickerNES)" /><br />
      <sub><b>Super Mario Bros.</b> · NES (QuickerNES)</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="380">
      <img src="https://raw.githubusercontent.com/ToolAssisted-run/.github/main/showcase/jaffarplus-anotherworld.webp" width="360" alt="JaffarPlus searching Another World on Sega Genesis (QuickerGPGX)" /><br />
      <sub><b>Another World</b> · Sega Genesis (QuickerGPGX)</sub>
    </td>
    <td align="center" width="380">
      <img src="https://raw.githubusercontent.com/ToolAssisted-run/.github/main/showcase/jaffarplus-offroad.webp" width="360" alt="JaffarPlus searching Super Off Road on SNES (QuickerSnes9x)" /><br />
      <sub><b>Super Off Road</b> · SNES (QuickerSnes9x)</sub>
    </td>
  </tr>
</table>
<sub><b>Main line</b> (full color) is preserved as JaffarPlus advances, while competing branches (<b>cyan ghosts</b>) are kept in the frontier or <b>pruned</b> (<b>red &#10005;</b>).</sub>
</div>

## Highlights

* **Fast and parallel** — built for many-core CPUs, with NUMA-aware memory and hash-based
  deduplication of already-seen states so it scales to large search spaces.
* **Multi-platform** — one engine drives 15+ emulation cores: NES, SNES, Sega Genesis / Master
  System / Game Gear, Game Boy / Color / Advance, Atari 2600, Doom, Prince of Persia, and more.
* **Reward-guided** — you steer the search declaratively with rules, conditions, and *reward
  magnets* in a JSON config; no recompilation needed to retune a search.
* **Extensible** — adding a new game is dropping one header into `games/`; registration is fully
  automatic. Any emulator exposing save/load state + advance-frame can be wrapped behind a common API.
* **Reproducible** — every solution replays deterministically and can be rendered to frames or video
  for analysis.

## Quick start (no ROM required)

JaffarPlus ships a self-contained puzzle on its in-repo test core, so you can build and run a real
search on any machine:

```bash
# Build with the ROM-free test core
meson setup build -Demulator=TestEmulator
ninja -C build

# Validate the configuration, then run the search (finds the optimal 8-move path on a 5x5 grid)
./build/jaffar docs/examples/gridwalker.jaffar --dryRun
./build/jaffar docs/examples/gridwalker.jaffar

# Replay the solution it found
./build/jaffar-player docs/examples/gridwalker.jaffar /tmp/jaffar.gridwalker.best.sol \
    --reproduce --unattended --exitOnEnd
```

See **[Getting Started](https://jaffarplus.toolassisted.run/01-getting-started/)** for the full walkthrough, including how to
build for a specific console core and game.

# Documentation

📖 **Browse it online:** the manual is published at
**https://jaffarplus.toolassisted.run/**, with the C++ engine API reference at
**https://jaffarplus.toolassisted.run/api/**.

A complete user & developer manual lives in **[`docs/`](https://jaffarplus.toolassisted.run/)**:

| Chapter | What it covers |
| ------- | -------------- |
| [1. Getting Started](https://jaffarplus.toolassisted.run/01-getting-started/) | Build JaffarPlus, run your first search (no ROM), read the output, replay a solution. |
| [2. Configuration Reference](https://jaffarplus.toolassisted.run/02-config-reference/) | Every section and key of a `.jaffar` file: type, default, and meaning. |
| [3. Rules, Conditions & Rewards](https://jaffarplus.toolassisted.run/03-rules-and-rewards/) | Steering the search: properties, conditions, reward actions, and magnets (illustrated). |
| [4. Search Concepts & Tuning](https://jaffarplus.toolassisted.run/04-search-concepts/) | How the search, state hashing, and NUMA/threading work — and which knobs to turn. |
| [5. Adding a Game or Emulator](https://jaffarplus.toolassisted.run/05-adding-a-game/) | Register a new game or emulator and expose its properties and actions. |
| [6. Tooling Reference](https://jaffarplus.toolassisted.run/06-tooling/) | `jaffar`, `jaffar-player`, headless screenshots, video rendering, environment overrides. |
| [7. Understanding the Output](https://jaffarplus.toolassisted.run/07-understanding-output/) | What every field of `jaffar`'s per-step report means, and how to read a run at a glance. |
| [8. Jaffar Player Interface](https://jaffarplus.toolassisted.run/08-player-interface/) | `jaffar-player`'s interactive commands, options, and workflows: replay, navigate, extract a save-state, screenshots. |

A C++ **API reference** for the engine internals is generated from the source with Doxygen — browse
it [online](https://jaffarplus.toolassisted.run/api/), or build it locally with
`doxygen Doxyfile` (output in `build/doxygen/html/`).

# Built-in Emulator Support

## Consoles

| Console                  | Core(s)                                                                      |
| --------                 | -------                                                                      |
| Atari 2600               | [QuickerStella](https://github.com/ToolAssisted-run/quickerStella)             |
| Atari 2600               | [Atari2600Hawk](https://github.com/CasualPokePlayer/libAtari2600Hawk)        |
| NES                      | [QuickerNES](https://github.com/ToolAssisted-run/quickerNES)                   |
| NES                      | [QuickerNesHawk](https://github.com/ToolAssisted-run/QuickerNesHawk)           |
| SNES                     | [QuickerSnes9x](https://github.com/ToolAssisted-run/quickerSnes9x)             |
| Sega Genesis             | [QuickerGPGX](https://github.com/ToolAssisted-run/quickerGPGX)                 |
| Sega CD                  | [QuickerGPGX](https://github.com/ToolAssisted-run/quickerGPGX)                 |
| Sega SG-1000             | [QuickerGPGX](https://github.com/ToolAssisted-run/quickerGPGX)                 |
| Sega Master System       | [QuickerGPGX](https://github.com/ToolAssisted-run/quickerGPGX)                 |
| Gameboy Advance          | [QuickerMGBA](https://github.com/ToolAssisted-run/quickerMGBA)                 |
| Gameboy / Gameboy Color  | [QuickerGambatte](https://github.com/ToolAssisted-run/quickerGambatte)         |

## Game-Specific

| Game                   | Core(s)                                                          | Target                       | Notes |
| ---------------------- | ---------------------------------------------------------------- | ---------------------------- | ----- |
| Prince of Persia       | [QuickerSDLPoP](https://github.com/ToolAssisted-run/quickerSDLPoP) | LibTAS+PCem                  | Many PoP ports share this same (Apple II / DOS) game logic |
| Another World          | [QuickerNEORAW](https://github.com/ToolAssisted-run/QuickerNEORAW) | DOS                          | This AW interpreter only works with DOS files |
| Another World          | [QuickerRAWGL](https://github.com/ToolAssisted-run/quickerRAWGL)   | Multiple                     | This AW interpreter works with most AW ports |
| Super Mario Bros (NES) | [QuickerSMBC](https://github.com/ToolAssisted-run/quickerSMBC)     | Bizhawk 2.9.2                | Inaccurate in transitions, but good for solving levels |
| Arkanoid (NES)         | [QuickerArkbot](https://github.com/ToolAssisted-run/QuickerArkBot) | Bizhawk 2.9.2 (NesHawk Core) | |
| Doom                   | [QuickerDSDA](https://github.com/ToolAssisted-run/quickerDSDA)     | Doom / Doom II               | |
| Sokoban                | [QuickerBan](https://github.com/SergioMartin86/quickerBan)       | Sokoban (all)                | |

Author
=============

- Sergio Martin (eien86)
  + Github: https://github.com/SergioMartin86
  + Twitch: https://www.twitch.tv/eien86
  + Youtube: https://www.youtube.com/channel/UCSXpK3d6vUq58fjgF5jFoKA
  + ToolAssisted: https://toolassisted.run/authors/eien86

- A list of TAS movies produced by eien86 using JaffarPlus can be found [here](https://tasvideos.org/Subs-List?user=eien86&statusfilter=6)

- Contributions via pull requests are highly appreciated.

- Thanks to:
  + This work is based on [Jaffar](https://github.com/SergioMartin86/jaffar), a solver for the original Prince of Persia (DOS).
  + The Bizhawk development team (YoshiRulz, feos, Morilli, CasualPokePlayer, NattTheBear, Alyosha, feos, zeromus, and many others)
  + Dávid Nagy and all SDLPoP developers
  + Gregory Montoir and Fabien Sanglard (authors of Fabother World)
  + Eke-Eke and all Genesis Plus GX developers
  + Shay Green, Christopher Snowhill and all QuickNES developers
  + sbroger (a.k.a Chef Stef), developer of Arkbot
  + Mitchell Sternke, developer of SMB-C
  + sinamas, et al. for Gambatte-Speedrun
  + Vicki Pfau, et al. for MGBA
  + Alexander Lyashuk (mooskagh, crem) for kickstarting the idea of creating a TASing bot.
  + The authors of DSDA
  + The authors of the third party libraries used.

- JaffarPlus's own source code is distributed freely under the [MIT License](LICENSE) for any purpose and use, as long as:
  + The license and proper credits to its author are preserved
  + If you publish a TAS or any public work using this software, I'd appreciate you mention it and linking this repository in your description

- A note on the emulator cores: JaffarPlus builds against emulation cores that are included as
  separate git submodules and are licensed under the GPL (v2 or v3, depending on the core). The MIT
  license above covers only the source code in this repository. A binary you build links one of
  those cores and is therefore a derivative work under that core's GPL — so if you choose to
  distribute such a binary, it must be distributed under the corresponding GPL terms.

- Development note: parts of this software were developed with the assistance of AI tools.
