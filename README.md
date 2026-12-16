# foot (patched by adachi)

this is a modified build of foot with kitty graphics protocol support (`t=f`, PNG/RGBA, zlib compression, animations, placement sizing/offsets, chunked transfers), a configurable cursor trail and linear-light glyph blending.

for full documentation, configuration, and the original project, see:
https://codeberg.org/dnkl/foot

## changes in this fork

- kitty graphics protocol support via APC `ESC _ G … ST`, including transmit/display/delete/query, PNG/RGBA data, `o=z` compression, chunked transfers and animated images
- inline image rendering through the terminal image pipeline
- file-transfer medium (`t=f`, including fastfetch/chafa style workflows)
- placements with `c=` / `r=` sizing, source rectangles, pixel offsets and z-index
- configurable cursor trail (`trail`, `trail-delay`, `trail-decay`, `trail-start-threshold`, `trail-color` in `[cursor]`) and linear-light glyph blending (`linear-glyph-blending` in `[tweak]`)
- updated package build target: `foot-kgp`

## Example

![Kitty graphics example](doc/kitty-example.png)
