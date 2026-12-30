```
 _____                          _   _              ⠀⠀⠀⠀⠀⠀⠀⠀⣀⣤⣴⣶⣶⣶⣶⣶⣶⣦⣤⣀
/  __ \                        | | (_)             ⠀⠀⠀⠀⠀⣠⢶⠿⠋⠉⠀⠀⠀⠀   ⠀ ⠀⠉⠙⠿⣶⣄
| /  \/ ___  ___ _ __ ___   ___| |_ _  ___ ___     ⠀⠀⠀⢠⣞⢿⣷⣄⠀⠀⠀⠀⠀⠀⠀⠀    ⠀⠀⠀⠈⠻⣷⡄
| |    / _ \/ __| '_ ` _ \ / _ \ __| |/ __/ __|    ⠀⠀⢠⡿⠃⠀ ⠙⢿⣷⣄⢤⣄⠀⠀⣠⣤⣄⠀⠀  ⠀⠀⠘⢿⡄
| \__/\ (_) \__ \ | | | | |  __/ |_| | (__\__ \    ⠀⢀⣿⠃⠀ ⠀⣀⣤⣝⢿⣷⣝⢦⣴⣿⣿⣿⣷⣤⣀⠀⠀ ⠘⣿⡀
 \____/\___/|___/_| |_| |_|\___|\__|_|\___|___/    ⠀⢸⣿⠀ ⠠⠾⠿⠿⠿⠷⠝⢿⣷⣝⠿⠿⠿⠿⠿⠿⠷⠄ ⠀⣿⡇
______ _           _     _                         ⠀⢸⣿⠀ ⠐⣶⣶⣶⣶⣶⣶⣶⣝⢿⣷⣔⢶⣶⣶⣶⣶⠂⠀ ⣿⡇
|  _  (_)         | |   | |                        ⠀⠈⣿⡄⠀ ⠈⠻⢿⣿⣿⣿⣿⣿⣷⣝⢿⣷⣝⠿⠟⠁⠀ ⢠⣿⠁
| | | |_ ___  __ _| |__ | | ___ _ __               ⠀⠀⠘⣷⡄⠀  ⠀⠀⠉⠙⠛⠛⠛⠛⠛⠓⠙⢿⣷⣄⠀ ⢠⣾⠃
| | | | / __|/ _` | '_ \| |/ _ \ '__|              ⠀⠀⠀⠘⢿⣦⡀⠀ ⠀⠀⠀⠀⠀⠀ ⠀ ⠀⠀ ⠀⠙⢿⣷⡽⠃
| |/ /| \__ \ (_| | |_) | |  __/ |                 ⠀⠀⠀⠀⠀⠙⠿⣶⣄⣀⠀⠀⠀⠀     ⠀⣀⣠⣶⠷⠋
|___/ |_|___/\__,_|_.__/|_|\___|_|                 ⠀⠀⠀⠀⠀⠀⠀⠀⠉⠛⠻⠿⠿⠿⠿⠿⠿⠿⠟⠛⠉
```

Server plugin that keeps applied custom cosmetics (structure skins, item skins, player hair/eyebrow/facial hair
cosmetics) from reaching clients, to stop the crashes that come with downloading and displaying them (console
players are hit hardest), plus an optional admin command to strip cosmetics off everything without removing the
item, structure or creature they are on.

**Status: in use.** Console players get no structure or item skins by default (PC players keep theirs; nothing on the
server changes); structure blocking is verified on Xbox Series X, Series S and PS5, item blocking so far with PC players
handled as consoles. Which platforms are blocked is a list (added in 0.61). Opt-in `/hideskins` for PC players (file or
MariaDB storage shared across a cluster). An optional PC skin delay shortens logins at heavily skinned bases.
Report-first, backed-up structure strips for the whole map, one tribe (admin) or your own tribe (`/stripskins`), all
undoable with `Restore`. Item skin strips on entry and on load, an apply guard and an item data filter, all off by
default. 0.7 removed the investigation probes and renamed the PC skin delay settings (old names still work). Player
hair / eyebrow / facial hair cosmetics are not handled yet.

**Last maintenance release before the server API's fmt/spdlog update.** Version 1.4 works on every API version and
fork that uses the old spdlog 0.16 / fmt 4.1, and stays available under Releases. The updated API is planned to keep
loading plugins built for the old one. Once the next version of this plugin is out, 1.4 is marked as deprecated and
gets no more patches.

| Folder | Game | Server API (submodule) |
|---|---|---|
| [`ASA`](ASA/README.md) | ARK: Survival Ascended | [AsaApi](https://github.com/bushome/AsaApi) at `ASA/extern/AsaApi` |

ASA only: cosmetics exist only in ASA, so there is no ASE version.

The folder is a self-contained Visual Studio solution. Clone with submodules:

```
git clone --recurse-submodules https://github.com/bushome/CosmeticsDisabler.git
```

or, in an existing clone:

```
git submodule update --init --recursive
```

## License

MIT, see [LICENSE](LICENSE). Third-party code compiled into the plugin DLL is listed in
[THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

## Version 1.4

[Download](https://github.com/bushome/CosmeticsDisabler/releases/tag/v1.4). ASA. Existing configs and databases keep working.

- Players who join before the database has answered get their saved choice as soon as it does.
- A choices file that cannot be opened is never written over.
- An error while a skin message is checked can no longer stop the server.

## Development

Developed with AI assistance (Claude Opus 5.5 and Codex GPT 6.2 Sol). Every change was reviewed and tested on a dedicated test server
before going live.
Work from 2026-12-21 onward uses Claude Opus 5.6 in place of Opus 5.5.

Coding conventions and the review and testing process: [bushome/standards](https://github.com/bushome/standards).
