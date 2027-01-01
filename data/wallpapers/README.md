# Backgrounds

The desktop's own backgrounds, drawn for FreeBSD-X (MIT, like the rest): the X as two
bars with cut ends. None is shown until one is chosen (Settings > Wallpaper lists them,
by the small copies in `thumbs/`).

The pictures are made from the drawings in `src/`:

    rsvg-convert -w 2560 -h 1440 src/glow.svg -o glow.png
    rsvg-convert -w 192 -h 108 src/glow.svg -o thumbs/glow.png

Black X: glow, blue, horizon, daylight. Blue and white X: beam, blade, horizon-blue,
daylight-blue.
