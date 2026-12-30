# UI simulator

Runs the real `firmware/main/ui.c` on a PC with LVGL 9.5.0, taps through every screen and saves screenshots. No board needed.

```
git clone --depth 1 -b v9.5.0 https://github.com/lvgl/lvgl.git /tmp/lvgl
cmake -S firmware/tools/ui-sim -B /tmp/ui-sim -DLVGL_DIR=/tmp/lvgl
cmake --build /tmp/ui-sim -j
mkdir -p /tmp/shots && /tmp/ui-sim/ui-sim <covers folder> /tmp/shots
```

`<covers folder>` holds optional `0.rgb565` to `8.rgb565` files (96x96, little endian). Without them the cards show the console name. Prices, sales and most titles are demo data.
