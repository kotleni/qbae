# qbae level editor

Minimal level editor for Quake III maps with an ImGui UI, plus the
in-tree map tools it builds on:

- `src/` — editor GUI (projects start screen, file-tree sidebar,
  2D views + simple 3D preview, brush/entity properties, shader text
  editor, TGA preview, compile & launch workflow)
- `tools/q3map2`, `tools/common`, `tools/libs`, `tools/include` —
  map compiler sources from NetRadiant-custom (GPL-2.0, see
  `tools/LICENSE-GPL-2.0.txt`); Assimp model loading is stubbed out
  (`Q3E_NO_ASSIMP` in `tools/q3map2/model.cpp`), native Q3 model
  loaders remain
- `tools/mbspc` — BSPC fork for bot AAS generation (GPL-2.0)
- `third_party/imgui` — Dear ImGui 1.91.5 (MIT, see its LICENSE.txt)

## Build

Requires: g++, SDL2 dev, glib-2.0, libxml2, libpng, libjpeg, zlib.

```
make            # bin/leveleditor, bin/q3map2, bin/mbspc
make bin/leveleditor   # editor only
```

## Workflow

Projects live in `~/.qbae/projects/<name>/` (`maps/`, `textures/`,
`scripts/`, plus a `project.txt` remembering the last opened level).
Compiled output goes to `~/.q3a/<name>/` — the `fs_game` directory.

1. Run `bin/leveleditor`: a projects screen lists existing projects
   (**Open** / **Delete**, delete removes the source only — the
   compiled `~/.q3a/<name>/` is kept) and can create a new project by
   name (seeds the demo textures + `custom.shader`, then opens it).
2. Opening a project restores its last opened level. The left sidebar
   shows the project file tree: click a `.map` to switch levels
   (unsaved-changes prompt included), `x` deletes files after a
   confirmation dialog, **+ Create** is the only way to add levels
   (Level empty/demo template) and shader scripts (generated from the
   project's textures). Place extra `.tga` files in `textures/`
   subfolders any time and hit **Refresh files**.
3. Clicking a texture opens a floating preview window; clicking a
   `.shader` opens a floating raw-text editor with **Save**.
4. Edit brushes/entities in the ortho/3D views, **Save Map**.
5. **Build → Compile …** syncs textures/scripts into `~/.q3a/<name>/`
   and runs in-tree `q3map2` (bsp + vis + light) and `bspc` (AAS) for
   the current level (**Run** = that compile + launch);
   **Compile All Levels** additionally compiles every level in the
   project. Output is streamed to the log pane.
6. **Launch in Game / Run** starts the engine windowed (960×540) with
   `+set fs_game <ProjectName> +map <level>`. Native game modules are
   *not* copied into the output dir — the engine finds them in its
   own `baseq3/` (running a bare `~/.q3a/quake3e.x64` falls back to
   stock QVM gamecode, maps still load).

Brushes are axis-aligned boxes only (rotated brushes load as their
bounding box). Textures are referenced by shader name; the demo set
(`custom/floor01` etc.) is seeded at project creation and by
`--generate-demo`.

## CLI

```
bin/leveleditor --generate-demo ~/.q3a/custom
bin/leveleditor --compile ~/.q3a/custom/maps/demo.map ~/.q3a/custom [q3map2] [bspc]
```
