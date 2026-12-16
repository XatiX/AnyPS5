# Overlay font (Inter)

The in-game performance overlay uses signed distance field atlases of Inter,
licensed under the SIL Open Font License 1.1 (see `OFL.txt`, copied verbatim
from the release's `LICENSE.txt`).

- Upstream: https://github.com/rsms/inter
- Release: v4.1, https://github.com/rsms/inter/releases/download/v4.1/Inter-4.1.zip
- Zip sha256: `9883fdd4a49d4fb66bd8177ba6625ef9a64aa45899767dde3d36aa425756b11e`
- `extras/ttf/Inter-Regular.ttf` sha256 `40d692fce188e4471e2b3cba937be967878f631ad3ebbbdcd587687c7ebe0c82`
- `extras/ttf/Inter-SemiBold.ttf` sha256 `78a843fade9d4612a5567302fb595b56976eb5fcebf4fea5a5912d638bafcde3`
- `LICENSE.txt` sha256 `262481e844521b326f5ecd053e59b98c8b2da78c8ee1bdbb6e8174305e54935a`

The TTFs are not committed; only the generated
`core/libs/prx/libSceAgcDriver/Execution/include/OverlayFontData.inc` is.

## Regenerate

Needs Python 3 with Pillow (FreeType support) and numpy. Download the zip,
verify the hashes above, extract the two TTFs into a scratch directory, then:

    python3 tools/gen_overlay_font.py --regular <dir>/Inter-Regular.ttf --semibold <dir>/Inter-SemiBold.ttf
    # verify the committed file is current (exit 1 if different):
    python3 tools/gen_overlay_font.py --regular ... --semibold ... --check
    # optional legibility PNG (1x text plus 3x bilinear digits):
    python3 tools/gen_overlay_font.py --regular ... --semibold ... --png out.png

Glyph set: ASCII 0x20..0x7E plus U+00B7, U+00D7, U+00B0, U+2192. 24 px em,
spread 4 px (0.5 px per level), 4-bit SDF (8 = outline), atlas stored as little-endian unsigned long long hex literals. Units are documented at the top of the
generated file.
