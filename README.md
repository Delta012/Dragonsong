# Dragonsong

DLL for Dragonsong - A Skyrim Overhaul

### User Requirements
- **Skyrim Special Edition (SE / AE / VR)** — tested on `1.6.1170.0`.
- **[SKSE64](https://skse.silverlock.org/)** — this is an SKSE plugin.
- **[Address Library for SKSE Plugins](https://www.nexusmods.com/skyrimspecialedition/mods/30312)** or **[VR Address Library for SKSEVR](https://www.nexusmods.com/skyrimspecialedition/mods/58101)**

### Building Requirements
- **[XMake](https://xmake.io)** 2.8.2 or newer.
- **C++23 compiler (MSVC)** — Visual Studio 2022 BuildTools.

### Clone and Build
Open a terminal and run the following commands:

```
git clone https://github.com/Delta012/Dragonsong.git --recursive
cd Dragonsong
git submodule update --init --recursive
xmake build
```

## License

This program is free software: you can redistribute it and/or modify it under the
terms of the **GNU General Public License** as published by the Free Software
Foundation, either **version 3** of the License, or **(at your option) any later
version** (see [`LICENSE`](LICENSE)), together with the **Modding Exception** and
**GPL-3.0 Linking Exception** described in [`EXCEPTIONS`](EXCEPTIONS).

This plugin statically links against
[CommonLibSSE-NG](https://github.com/alandtse/CommonLibSSE-NG) (branch `ng`),
which is distributed under the **GPL-3.0-or-later** license with the same
**Modding Exception** and **GPL-3.0 Linking Exception**. Because a statically
linked plugin forms a combined work with it, this project is licensed under the
GPL-3.0-or-later, consistent with CommonLibSSE-NG's terms.
