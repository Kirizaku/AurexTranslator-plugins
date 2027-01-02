# Aurex Translator Plugins

A collection of plugins for Aurex Translator — a cross-platform real-time text translator for Windows and Linux (X11/Wayland) that supports both OCR screen capture and plugin-based text hooking.

## 📁 Repository Structure

```
aurextranslator-plugins/
├── 📁 example/      # Basic plugin example and test target
├── 📁 injector/     # libat-injector: wrapper library for managing at-injector
│ └── 📁 bin/        # at-injector: CLI utility for loading/unloading libraries
├── 📁 games/        # Game-specific plugins
│ └── 📁 imhhw/      # If My Heart Had Wings
├── 📁 engines/      # Engine-specific plugins
│ ├── 📁 renpy/      # Ren'Py visual novel engine
│ ├── 📁 kirikiri/   # KiriKiri / KiriKiriZ visual novel engine
│ ├── 📁 unity/      # Unity games (Mono and IL2CPP)
│ └── 📁 textractor/ # Textractor for Windows games, including Wine and Proton
├── 📁 overlay/      # libat-overlay: in-game overlay (translated text over the game, frame capture)
```


## 🧩 Architecture & How It Works

The system consists of four key components that exchange data via a **named-pipe/socket protocol**:

### 1. Game/Engine Plugins (`games/*`, `engines/*`)
- Dynamic libraries written for specific games or game engines
- Intercept text output functions and pass the original text over the pipe

### 2. Injection Infrastructure (`injector/`)
- `libat-injector` — wrapper library that manages `at-injector`: launches it with the required parameters and organizes data exchange via a named-pipe/socket IPC
- `at-injector` (in `bin/`) — CLI utility for loading (`load`) or unloading (`unload`) libraries into the address space of a running process. Available for x86 and x64.

### 3. In-game Overlay (`overlay/`)
- `libat-overlay` — draws translated text over the game, captures frames for OCR, and supports experimental mouse control for moving/resizing the panel and using overlay controls
- Windows: one DLL, loaded into the game by `libat-injector`, that hooks Direct3D 9/10/11/12 and OpenGL and is also registered as a Vulkan layer
- Linux: a Vulkan layer and an OpenGL `LD_PRELOAD` shim, both enabled by a launcher script that Aurex Translator creates
- Talks to the application over its own named-pipe/socket protocol (`include/host/overlay_protocol.h`)

### 4. Aurex Translator
- Main application that receives text from plugins, translates it using the selected service, and displays it in a separate window

## 📦 Building All Plugins

### Requirements
- Qt6
- libcap (on Linux)
- Overlay, Linux: Vulkan, OpenGL and EGL development packages (`libvulkan-dev`, `libgl-dev`, `libegl-dev`)

### Instructions

```bash
git clone https://github.com/kirizaku/aurextranslator-plugins.git
cd aurextranslator-plugins
mkdir build && cd build
cmake .. -DBUILD_EXAMPLE_PLUGIN=ON   # ← enables building the example plugin
cmake --build .
```

> **NOTE:** `BUILD_EXAMPLE_PLUGIN` option controls whether the example plugin and test target are built. It is disabled by default, so you must explicitly enable it.

After a successful build, binaries and dynamic libraries will be placed in the plugins/ directory at the project root. The compiled example can be found in `example/output/`.

## ⚙️ Linux: Setting permissions for injection

On Linux, process injection requires `ptrace` privileges. To prevent the program from asking for admin rights every time, run these commands **once** after building or installing:

```bash
sudo setcap cap_sys_ptrace+ep /path/to/at-injector_x86
sudo setcap cap_sys_ptrace+ep /path/to/at-injector_x64
```

> **NOTE:** If you rebuild the plugins, the permissions will be reset — you need to run the commands again.

## 📥 Installation

Copy the built plugins to the Aurex Translator plugins directory:

| Platform | Path |
|-----------|------|
| Linux | `~/.config/AurexTranslator/plugins/` |
| Windows | `%LOCALAPPDATA%\AurexTranslator\plugins\` |

## 🔧 Development

The repository provides a template (`example/`) for creating new plugins.

### What's included in the example

| File | Purpose |
|------|------------|
| `libat-example.so` | Sample plugin implementing the basic interception interface |
| `test_target` | Test target program that simulates a game's behavior |

### How to run the demo

1. **Launch the target**
   ```bash
   ./example/output/test_target
   ```

2. **Configure Aurex Translator**
   - Open **Text Processing → HOOK**
   - Select the `test_target` process as the injection target

3. **Check the result**
   - The plugin will intercept `fwrite` function calls in `test_target`
   - The captured text will appear in the Aurex Translator window
  
## 📄 Licenses

**Important!** Different components of this repository are distributed under different licenses:

| Component | License | Path |
|-----------|----------|------|
| **Game plugins** (`games/*`) | MIT | `/games/` |
| **Engine plugins** (except Textractor) | MIT | `/engines/` |
| **libat-textractor** | [GPL-3.0-or-later](engines/textractor/LICENSE) | `/engines/textractor/` |
| **Textractor CLI and texthook.dll** | [GPL-3.0](engines/textractor/third_party/LICENSE) | `/engines/textractor/third_party/` |
| **Example plugin** (`example/*`) | MIT | `/example/` |
| **libat-injector** | GPL-3.0 | `/injector/libat-injector/` |
| **at-injector** (CLI utility) | MIT | `/injector/bin/` |
| **libat-overlay** (in-game overlay) | GPL-2.0-or-later, includes code from obs-vkcapture, obs-studio, MangoHud, ReShade and Dear ImGui (see [`overlay/NOTICE`](overlay/NOTICE)) | `/overlay/` |

Textractor and MinHook sources are bundled locally for the x86 and x64 builds. See [Textractor credits and revisions](engines/textractor/NOTICE).

Bundled third-party code keeps its own license file next to it: Hacker Disassembler Engine (BSD 2-clause, `include/hook/hde/`), Python 3.10 headers (PSF License, `engines/renpy/src/python/`), Dear ImGui (MIT, `overlay/third_party/imgui/`) and Microsoft Detours (MIT, `overlay/third_party/detours/`). ReShade-derived Windows input handling is BSD-3-Clause (see `overlay/NOTICE`). On Linux `libat-injector` also links libcap statically (BSD-3-Clause or GPL-2.0) and Qt dynamically (LGPL-3.0). Binary releases ship the full license texts in `THIRD-PARTY-LICENSES`.
