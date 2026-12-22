COLOUR-GRADING LUTS
===================
Pick one in the settings panel: System > Picture > LUT (shown with
"Show advanced settings" on). "LUT strength" mixes it in.

Each file is an image N*N pixels wide and N high (1024x32 or 4096x64):
N squares side by side, the same layout ReShade LUTs use, so most
ReShade LUTs work here. PNG, BMP, JPG and TIFF are read.

To make your own: take a screenshot of the game, colour-grade it in an
image editor (curves, levels, colour balance...), apply exactly the same
adjustments to neutral_32.png, save it under a new name in this folder
and pick it in the menu. Adjustments that move pixels (blur, sharpen,
resize) will break a LUT.
