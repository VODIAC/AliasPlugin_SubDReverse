# SubD Reverse for Autodesk Alias

SubD Reverse recovers an editable subdivision cage from selected Alias NURBS patches. It reads rational NURBS boundaries, detects shared seams and pole faces, fits Catmull–Clark control points, and creates native Alias SubD objects.

## Install on Windows

Choose the plugin built for your 64-bit Alias version.

### Alias 2027.1

1. Download the [Alias 2027.1 plugin](https://github.com/VODIAC/AliasPlugin_SubDReverse/raw/refs/tags/native-v0.6.1.1/alias_subd_reverse_0.6.1.plugin) and load it in the Alias Plug-in Manager.
2. Start **SubD Reverse** from the Subdivision palette.
3. Select NURBS surfaces or their groups. Press **Space** in the viewport or click **Update** to preview the recovery.
4. Use **Merge Edge** and **Pole Face** to adjust the preview. Press **Space** again or click **Accept** to create the cage. **Keep originals** is enabled by default.

The native panel provides explicit **Merge Edge**, **Pole Face**, and **Accept** buttons and uses Alias’s default palette appearance. **Reset** restores the rendered highlight colors. The color swatches refresh when the panel is reopened.

### Alias 2026.1

1. Download the [Alias 2026.1 plugin](https://github.com/VODIAC/AliasPlugin_SubDReverse/raw/refs/tags/native-v0.6.1.2/legacy2026/alias_subd_reverse_0.6.1.plugin) and load it in the Alias Plug-in Manager.
2. Select NURBS surfaces or their groups and click **SubD Reverse (Automatic)** in the Subdivision palette. The command detects creases, creates cages directly, and keeps the original surfaces.

The 2026.1 edition provides automatic conversion. The interactive preview and manual Merge Edge and Pole Face editing are available in the 2027.1 edition.

The repository also contains the original `alias_subd_reverse_0.6.1.py` implementation.

## Build from source

Install the Alias 2027.1 OpenAlias SDK, MSVC x64 Build Tools with C++ support, and a Windows SDK. From the repository root, set `ALIAS_LOCATION` to the Alias installation folder and run `build.cmd` in a Command Prompt.

```bat
set "ALIAS_LOCATION=%ProgramFiles%\Autodesk\AliasAutoStudio2027.1"
build.cmd
```

The build places `alias_subd_reverse_0.6.1.plugin` in `build\`. The plugin runs inside Alias and requires no Python packages.

For Alias 2026.1, install its matching OpenAlias SDK and run this from the repository root.

```bat
set "ALIAS_2026_LOCATION=%ProgramFiles%\Autodesk\AliasAutoStudio2026.1"
legacy2026\build.cmd
```

The 2026.1 build places the plugin in `legacy2026\build\`.

## Verification

Run `build.cmd test` to check rational boundary matching, knot insertion, grid welding and merging, and cage fitting. The tests only need the MSVC toolchain.

To check a WIRE file, open an x64 Native Tools Command Prompt. Set `ALIAS_LOCATION`, `ALIAS_PRODUCT_KEY`, and `ALIAS_PRODUCT_VERSION` for your licensed Alias 2027.1 installation, then run `tests\run_wire_check.cmd "model.wire" "DAG node name"`. The harness writes the recovered cages and statistics as JSON.

In an Alias 2027.1 OpenModel comparison, both implementations recovered a single cage from 138 NURBS patches with zero skips and identical oriented face topology. The maximum distance between corresponding cage vertices was 3.2357 × 10⁻⁷ mm. The fixture produced zero creases, so the comparison covers the smooth case.

Run `legacy2026\tests\run_wire_check.cmd "model.wire" "DAG node name"` in an x64 Native Tools Command Prompt to test the Alias 2026.1 edition with a licensed OpenModel installation. The 2026.1 and 2027.1 native cages from the same fixture matched exactly at 147 vertices, 270 edges, and 124 faces.

The OpenModel comparison exercises NURBS reading, recovery, and fitting. Plug-in Manager loading and viewport interaction require an interactive Alias session.
