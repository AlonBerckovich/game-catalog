// GameDeck IoT - ESP32-P4 7" (VIEWE 7-1024x600) desk case
// Two-part friction snap case + gravity cradle stand. No screws, no glue, no tape.
// Units: millimetres. Z is the print/depth axis for the case parts; the stand is Z-up.
$fn = 48;
PART = "none";

// ---------------------------------------------------------------------------
// Board / display module (VIEWE drawing: 181 x 105.5, holes 174 x 98)
// ---------------------------------------------------------------------------
MOD_W   = 181.0;
MOD_H   = 105.5;
PANEL_T = 2.88;
PCB_T   = 1.60;
MOD_T   = PANEL_T + PCB_T;          // 4.48
HOLE_X  = 174.0;
HOLE_Y  = 98.0;

// ---------------------------------------------------------------------------
// Case
// ---------------------------------------------------------------------------
BEZ_W   = 205.0;
BEZ_H   = 129.5;
FRAME_T = 2.5;                       // front frame
BEZ_D   = 8.5;                       // total bezel depth
CAV_W   = 181.6;                     // 0.3 clearance around PCB
CAV_H   = 106.1;
WIN_W   = 160.0;                     // 2.7 mm black border visible
WIN_H   = 92.0;

BACK_W  = 210.6;                     // 2.8 mm front rim around the bezel
BACK_H  = 135.1;
BACK_D  = 25.0;                      // total back-cover depth
WALL    = 2.65;
CAV2_W  = BACK_W - 2 * WALL;         // 205.3
CAV2_H  = BACK_H - 2 * WALL;         // 130.3
BACK_T  = 3.0;                       // back wall

// USB-C side opening (three stacked ports on the board's short edge)
// Board is mirrored when viewed from the screen: component-side left = screen-side right.
USB_SIDE    = -1;                    // -1 = right side when facing the screen, +1 = left
USB_PORT_Y  = -3.25;                 // port cluster centre (slightly below case centre)
USB_OPEN_Y  = 38.0;                  // vertical opening height
USB_OPEN_Z0 = 1.0;                   // front edge (1 mm front lip stays intact)
USB_OPEN_Z1 = 19.0;                  // depth of the opening (back wall stays 6 mm)
USB_OPEN_X0 = 86.0;                  // inner end, inside the bezel cavity
USB_OPEN_X1 = 110.0;                 // outer end, well outside the back cover
USB_OPEN_R  = 4.0;                   // corner radius

// ---------------------------------------------------------------------------
// Stand (cradle, 15 deg, gravity only)
// ---------------------------------------------------------------------------
TILT    = 15.0;
STAND_W = 224.8;
STAND_D = 120.0;
STAND_BASE_H = 20.0;
STAND_FRONT = 30.0;                  // base forward of case front
STAND_BACK  = -90.0;                 // base behind case back
CASE_LIFT   = 26.5;                  // case bottom-front above desk
CASE_BACK_GAP = 3.0;                 // air gap behind the case for vents
LIP_H   = 15.0;                      // front lip height
LIP_Y   = 15.0;
CHEEK_T = 6.8;
CHEEK_H = 35.0;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
module rrect(w, h, r) {
    hull()
        for (x = [-w/2 + r, w/2 - r], y = [-h/2 + r, h/2 - r])
            translate([x, y]) circle(r = r);
}

module rbox(w, h, d, r) {
    linear_extrude(height = d) rrect(w, h, r);
}

// Rounded side window: removes the whole side wall in the port area so a
// right-angle USB-C plug can reach the board edge, then route the cable out.
module usb_side_cut() {
    hull()
        for (x = [USB_OPEN_X0 + USB_OPEN_R, USB_OPEN_X1 - USB_OPEN_R],
             y = [USB_PORT_Y - USB_OPEN_Y/2 + USB_OPEN_R,
                  USB_PORT_Y + USB_OPEN_Y/2 - USB_OPEN_R],
             z = [USB_OPEN_Z0 + USB_OPEN_R, USB_OPEN_Z1 - USB_OPEN_R])
            translate([x, y, z]) sphere(r = USB_OPEN_R);
}

module usb_side() {
    if (USB_SIDE > 0) usb_side_cut();
    else mirror([1, 0, 0]) usb_side_cut();
}

module bezel_print() {
    difference() {
        union() {
            // front frame
            rbox(BEZ_W, BEZ_H, FRAME_T, 8);
            // rear body ring (the board/glass sits in the opening)
            translate([0, 0, FRAME_T - 0.30])
                difference() {
                    rbox(BEZ_W, BEZ_H, BEZ_D - FRAME_T + 0.30, 8);
                    translate([0, 0, -1])
                        rbox(CAV_W, CAV_H, BEZ_D - FRAME_T + 2, 5);
                }
        }
        // window
        translate([0, 0, -1])
            rbox(WIN_W, WIN_H, FRAME_T + 2, 4);
        // USB-C side window
        usb_side();
    }
}

module back_print() {
    difference() {
        union() {
            // outer shell (back wall + side walls)
            rbox(BACK_W, BACK_H, BACK_D, 8);
        }
        // cavity, open at the front (print top)
        translate([0, 0, BACK_T - 0.01])
            rbox(CAV2_W, CAV2_H, BACK_D - BACK_T + 1, 7);
        // USB-C side window
        usb_side();
        // pry notch at the bottom (under the bezel edge)
        translate([-6, -BACK_H/2 - 1, BACK_D - 6])
            cube([12, 6, 7]);
        // back vents
        for (x = [-45, -15, 15, 45], y = [-45, -15, 15, 45])
            translate([x - 2, y - 7.5, -1])
                cube([4, 15, BACK_T + 2]);
        // side vents near the top
        for (y = [18, 38], z = [8, 16]) {
            translate([BACK_W/2 - 1, y, z]) cube([3, 12, 3]);
            translate([-BACK_W/2 - 2, y, z]) cube([3, 12, 3]);
        }
    }
    // friction ribs on the inside of the front rim (0.35 mm proud)
        translate([CAV2_W/2 - 0.35, -10, BACK_D - 6]) cube([0.70, 20, 6]);
    translate([-CAV2_W/2 - 0.35, -10, BACK_D - 6]) cube([0.70, 20, 6]);
        translate([-40, -CAV2_H/2 - 0.50, BACK_D - 6]) cube([20, 1.15, 6]);
    translate([20, -CAV2_H/2 - 0.50, BACK_D - 6]) cube([20, 1.15, 6]);
    // four alignment pins: the PCB holes locate the board, no screws
    for (sx = [-1, 1], sy = [-1, 1])
        translate([sx * HOLE_X/2, sy * HOLE_Y/2, BACK_T - 0.50]) {
            cylinder(d = 8, h = 15.70);
            translate([0, 0, 15.49]) cylinder(d = 2.8, h = 3.0);
        }
}

module module_visual() {
    // glass/panel, centred on the bezel
    color([0.02, 0.02, 0.025])
        translate([-MOD_W/2, -MOD_H/2, FRAME_T])
            cube([MOD_W, MOD_H, PANEL_T], center = false);
    // PCB
    color([0.04, 0.16, 0.30])
        translate([-MOD_W/2, -MOD_H/2, FRAME_T + PANEL_T])
            cube([MOD_W, MOD_H, PCB_T], center = false);
    // simple BUG screen badge; the screen is viewed from local -Z
    color([0.85, 0.03, 0.06])
        translate([0, 0, FRAME_T - 0.05])
            linear_extrude(0.05) rrect(44, 16, 3);
    color([1, 1, 1])
        translate([0, 0, FRAME_T - 0.13])
            linear_extrude(0.08)
                mirror([1, 0, 0])
                    text("BUG", size = 10, font = "Arial:style=Bold",
                         halign = "center", valign = "center");
}

module back_assembled() {
    translate([0, 0, BACK_D]) mirror([0, 0, 1]) back_print();
}

module case_assembled() {
    color([0.20, 0.22, 0.25]) bezel_print();
    module_visual();
    color([0.25, 0.27, 0.30]) back_assembled();
}

module usbc_visual() {
    // right-angle plug body sitting in the side window
    color([0.55, 0.56, 0.58])
        translate([USB_SIDE * 106, USB_PORT_Y, 10])
            cube([20, 18, 9], center = true);
    // cable exits downward along the side (not in the STL)
    color([0.12, 0.12, 0.13])
        hull() {
            translate([USB_SIDE * 116, USB_PORT_Y, 10]) sphere(d = 6);
            translate([USB_SIDE * 116, USB_PORT_Y - 44, 10]) sphere(d = 6);
        }
}

module case_in_stand() {
    // stand
    color([0.29, 0.31, 0.34]) stand_print();
    // case: bottom-front at CASE_LIFT, leaning back 15 deg
    translate([0, 0, CASE_LIFT])
        rotate([TILT, 0, 0])
            rotate([90, 0, 0])
                translate([0, MOD_H/2 + 12, 0])
                    case_assembled();
    // visual USB-C plug/cable (not in the STL)
    translate([0, 0, CASE_LIFT])
        rotate([TILT, 0, 0])
            rotate([90, 0, 0])
                translate([0, MOD_H/2 + 12, 0])
                    usbc_visual();
    // floor
    color([0.90, 0.90, 0.90])
        translate([-250, -250, -0.2]) cube([500, 500, 0.2]);
}

module case_back_view() {
    translate([0, 0, 0])
        rotate([90, 0, 0])
            translate([0, MOD_H/2 + 12, 0]) {
                case_assembled();
                usbc_visual();
            }
    color([0.90, 0.90, 0.90])
        translate([-250, -250, -0.2]) cube([500, 500, 0.2]);
}

module case_exploded() {
    color([0.20, 0.22, 0.25]) bezel_print();
    translate([0, 0, 23]) module_visual();
    color([0.25, 0.27, 0.30]) translate([0, 0, 50]) back_assembled();
}

module case_exploded_upright() {
    translate([0, 70, 0])
        rotate([90, 0, 0])
            translate([0, MOD_H/2 + 12, 0])
                color([0.20, 0.22, 0.25]) bezel_print();
    rotate([90, 0, 0])
        translate([0, MOD_H/2 + 12, 0])
            module_visual();
    translate([0, -70, 0])
        rotate([90, 0, 0])
            translate([0, MOD_H/2 + 12, 0])
                color([0.25, 0.27, 0.30]) back_assembled();
    color([0.90, 0.90, 0.90])
        translate([-250, -250, -0.2]) cube([500, 500, 0.2]);
}

module stand_print() {
    // base
    translate([-STAND_W/2, STAND_BACK, 0])
        cube([STAND_W, STAND_FRONT - STAND_BACK, STAND_BASE_H]);
    // body: hull of a bottom and top section, giving a 15 deg back rest
    hull() {
        translate([-STAND_W/2, STAND_BACK, STAND_BASE_H - 0.50])
            cube([STAND_W, (-27.15) - STAND_BACK, 0.2]);
        translate([-STAND_W/2, STAND_BACK, 145.1])
            cube([STAND_W, (-60.66) - STAND_BACK, 0.2]);
    }
    // front lip
    translate([-STAND_W/2, 0, STAND_BASE_H - 0.50])
        cube([STAND_W, LIP_Y, LIP_H]);
    // side cheeks around the bottom of the case
    for (sx = [-1, 1])
        translate([sx * (BACK_W/2 + 0.3), -24.15, STAND_BASE_H - 0.50])
            cube([CHEEK_T, LIP_Y + 24.15, CHEEK_H]);
    // back-rest ribs: 3 mm air gap behind the case, vents can breathe
    for (x = [-80, 0, 80])
        translate([x - 5, -27.15, 19.50])
            rotate([TILT, 0, 0])
                cube([10, 3, 100]);
}

module stand_hero() {
    color([0.29, 0.31, 0.34]) stand_print();
    color([0.90, 0.90, 0.90])
        translate([-250, -250, -0.2]) cube([500, 500, 0.2]);
}

if (PART == "bezel") bezel_print();
else if (PART == "back") back_print();
else if (PART == "stand") stand_print();
