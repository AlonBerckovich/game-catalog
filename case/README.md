# GameDeck P4 — 7" Snap-Fit Case + Gravity Stand

Printable desk enclosure for the **VIEWE 7-1024×600 ESP32-P4-C6** board
(JD9165 MIPI display + GT911 touch), designed for the **Bambu Lab P1S**.

**No screws. No glue. No tape. No hardware.** The case halves press together
with a friction fit; the board is located by four printed pins; the stand holds
the case by gravity.

![Model views](renders/model_views.png)

## Files

| File | Part | Size (mm) |
|---|---|---|
| `01_bezel.stl` | front bezel / display frame | 205.0 × 129.5 × 8.5 |
| `02_back_cover.stl` | back shell, vents, USB-C opening, 4 board pins | 210.6 × 135.1 × 25.0 |
| `03_stand.stl` | 15° gravity cradle | 224.8 × 120.0 × 145.3 |
| `GameDeck_P4_Case.scad` | parametric source | — |
| `renders/` | front, back, exploded, side | — |

All three parts fit the P1S 256 × 256 × 256 build volume. They do **not** fit
together on one plate — print them one at a time (three plates).

## Board fit

- PCB/glass module: **181 × 105.5 mm**
- Mounting-hole centres: **174 × 98 mm**, holes **3.2 mm** (used by printed
  alignment pins, not screws)
- Panel + PCB stack: **2.88 + 1.60 = 4.48 mm**
- Display active area: **154.6 × 86.4 mm**
- Front window: **160 × 92 mm** (2.7 mm of the black border stays visible)
- USB-C side opening: **38 × 18 mm** on the **right side when facing the
  screen**, centred vertically on the three stacked ports. It is cut through
  both the bezel and the back cover, with a 1 mm front lip and 6 mm of back
  wall left for strength. The opening removes the side wall down to the board
  edge so a right-angle plug reaches the port; the cable exits downward.
- Ventilation: 4 × 4 back slots, side slots, and a 3 mm air gap between the case
  back and the stand's back rest.

## Print settings (P1S)

- Material: **PETG** recommended (tough friction ribs, better heat resistance).
  PLA works but is more brittle at the snap/friction rim.
- Nozzle **0.4 mm**, layer **0.2 mm**, **3 walls**, **15% gyroid** infill,
  **no supports**.
- **Bezel:** print **front face down**; add a **5 mm brim** (thin front ring).
- **Back cover:** print **back face down** (vents on the bed); the cavity and
  pins point up.
- **Stand:** print **base down**; the 15° face and cradle need no supports.
- Approximate: bezel ~1.5 h / 70 g, back ~3 h / 150 g, stand ~8–10 h / 500–650 g
  depending on filament and infill.

## Assembly (no tools)

1. Put the board into the bezel: screen facing the window, with the USB-C ports
   toward the side window on the right (when facing the screen). The panel
   border sits behind the front frame.
2. Bring the back cover on: its four **2.8 mm pins** enter the board's 3.2 mm
   mounting holes, and the four internal posts press the PCB back. Press evenly
   around the rim until the bezel front is flush with the back cover rim.
3. The four friction ribs hold the halves together. No screws, no glue.
4. Set the case into the stand: bottom edge behind the front lip, back against
   the three ribs, so the screen leans back **15°**. Gravity holds it.
5. Route a **right-angle USB-C cable** through the side window on the right.
   The plug body sits in the 38 × 18 mm opening; the cable exits downward along
   the outside of the case.

To open: lift the case out of the stand, insert a fingernail in the **pry notch**
at the bottom centre, and pull the bezel away from the back cover. If the
friction is too tight after printing, lightly sand the four ribs (0.1–0.2 mm);
do not use glue or tape.

## Notes

- The screen in the renders is a **placeholder** (`BUG` badge). The real kiosk UI
  is the LVGL interface shown in the project screenshot.
- The case is sized from the VIEWE mechanical drawing (181 × 105.5, 174 × 98).
  If your revision differs, edit the parameters at the top of the `.scad` and
  re-export.
- The side window is sized for the three stacked USB-C ports (UART, USB2, USB3)
  and a right-angle plug. If your board has the ports on the other side, set
  `USB_SIDE = 1` in the SCAD and re-export.
- The back cover imports as one watertight mesh; the four alignment pins are part
  of it. In Bambu Studio use “Split to objects” only if you want to inspect the
  shells; print as one object.
- The stand is a **printed part**, not an external accessory; the case is not
  fastened to it. This keeps the case removable for cleaning or wall placement.

---

## עברית — תקציר

מארז תלת־ממדי ללוח **VIEWE 7" 1024×600 ESP32-P4-C6**, להדפסה ב-**Bambu Lab P1S**.

**בלי ברגים, בלי דבק, בלי סרט, בלי שום עזר חיצוני.** שני חצאי המארז נלחצים
וננעלים בחיכוך; הלוח ממוקם על ארבעה פינים מודפסים; המעמד מחזיק את המארז
בכובד משקלו.

### חלקים

- `01_bezel.stl` — מסגרת קדמית 205×129.5×8.5, חלון 160×92.
- `02_back_cover.stl` — גב 210.6×135.1×25, פתח USB-C בצד 38×18, אוורור, 4 פינים.
- `03_stand.stl` — מעמד בזווית 15°, 224.8×120×145.3.
- `GameDeck_P4_Case.scad` — קוד פרמטרי לשינויים.

### הדפסה

PETG מומלץ, פיה 0.4, שכבה 0.2, 3 קירות, 15% gyroid, **בלי תמיכות**.
בזל עם **brim 5 מ״מ** והדפסה כשהחזית על המשטח; גב כשהגב על המשטח; מעמד על הבסיס.
שלושה חלקים = שלושה משטחי הדפסה (אינם נכנסים יחד על 256×256).

### הרכבה

1. מניחים את הלוח בבזל כשהמסך לחלון ופתחי ה-USB-C כלפי הצד הימני (מבט אל המסך).
2. לוחצים את הגב: 4 הפינים נכנסים לחורי הברגים של הלוח, ארבע התושבות לוחצות
   על גב ה-PCB. לוחצים אחיד עד שהחזית ישרה עם שפת הגב.
3. החיכוך מחזיק את החצאים. אין ברגים/דבק.
4. מניחים את המארז במעמד: השפה התחתונה מאחורי השפה הקדמית, הגב על הצלעות,
   והמסך נשען אחורה 15°. הכובד מחזיק.
5. מעבירים כבל USB-C בזווית דרך הפתח הצדדי (38×18); הכבל יוצא כלפי מטה לאורך הצד.

לפתיחה: מרימים מהמעמד, מכניסים ציפורן בחריץ התחתון ומושכים את הבזל.
אם החיכוך חזק מדי — משייפים קלות את ארבע הצלעות (0.1–0.2 מ״מ). בלי דבק/סרט.

התמונות מציגות מסך דמה עם לוגו BUG; הממשק האמיתי הוא ממשק הקיוסק.
