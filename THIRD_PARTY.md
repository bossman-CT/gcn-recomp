# Third-party code and methods

## Dear ImGui

The in-game menu uses Dear ImGui, vendored in `third_party/imgui`. Its MIT license is in
`third_party/imgui/LICENSE.txt`.

## stb_image and stb_image_write

Texture packs' PNG files are read with stb_image 2.34, and the texture dump's are written with
stb_image_write, by Sean Barrett and others
(https://github.com/nothings/stb, commit 21866938), vendored in `third_party/stb`. It is in the
public domain or under the MIT license, as you choose; both are at the end of each file.

## Substitute system fonts

`fonts/` holds two pairs of substitute system fonts, made with Dolphin's gc-font-tool. Each
folder keeps its license next to the fonts.

- `fonts/font_western.bin`, `fonts/font_japanese.bin`: from Droid Sans, copyright Google,
  Apache License 2.0 (`fonts/font-licenses.txt`).
- `fonts/rounded/font_western.bin`, `fonts/rounded/font_japanese.bin`: from M PLUS Rounded
  1c, copyright The Rounded M+ Project Authors, SIL Open Font License 1.1
  (`fonts/rounded/font-licenses.txt`). They come from Dolphin pull request 14929; the
  license file names the commit.

## AMD FidelityFX Super Resolution 1

The present's upscaler (`runtime/gx/fsr1_glsl.h`, `render_set_upscaler`) implements the two
passes of AMD FidelityFX Super Resolution 1: EASU (edge-adaptive spatial upsampling) and RCAS
(robust contrast-adaptive sharpening). The GLSL is our own, written for GLSL 3.30 and GLSL ES
3.00. The method, its constants and its names are AMD's. AMD released FSR 1 under the MIT
license, which follows.

```
Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```
