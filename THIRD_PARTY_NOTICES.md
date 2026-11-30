# Third-party notices

Files taken from other projects, with their licenses. The rest of the port is PrBoom's GPL v2
or later; the OPL music files come from retro-go (GPL v2 or later); the board support package
and the drivers come from Espressif and M5Stack (Apache 2.0).

## HID report descriptor parser

`src/Tab5DOOM/components/prboom-esp32-compat/lx_hid_parse.c` and `include/lx_hid_parse.h`, from
[giltal/ESP32_P4_Launcher](https://github.com/giltal/ESP32_P4_Launcher) (commit `62cd99c`).

```
MIT License

Copyright (c) 2026 Gil Tal

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

--------------------------------------------------------------------------------
Third-party code

This license covers the original code of this project. It does not cover the
third-party emulator cores and game engines under apps/, or other third-party
components, which remain under their own licenses and copyright notices. See
"Credits and licensing" in README.md.
```

## 8x8 font

`src/Tab5DOOM/components/prboom-esp32-compat/include/font8x8_basic.h`, from
[dhepper/font8x8](https://github.com/dhepper/font8x8), by Daniel Hepper, public domain, after the
public-domain IBM VGA fonts.
