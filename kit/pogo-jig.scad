// Parametric 3D-Printable Pogo-Pin Alignment Jig for Amazon Echo 1st Gen (SK705DI / doppler)
// Targets the 4x5 (18-pad, 2.0 mm pitch) bottom debug cutout beneath the rubber foot.
//
// Default pin holes fit standard P75-E2 / P75-B1 spring pogo pins (1.02 mm barrel -> 1.15 mm printed hole).
// Adjust hole_d for your printer tolerance and pogo-pin diameter before printing!
//
// Pad orientation when viewed from the TOP of this jig (inserting pogo pins from the back):
//   TOP edge    = RESET pinhole side (Row 1: TX, D3, D1, D2, 3V)
//   BOTTOM edge = Power slot / CE0984 side (Row 4: +15V, +15V, CMD, D0, GND)

$fn = 48;

// --- Parameters (mm) ---
pitch        = 2.0;    // Exact pad pitch on SK705DI bottom PCB
hole_d       = 1.18;   // Clearance hole for 1.02 mm P75 pogo pin (tune +/- 0.08 mm for FDM)
cols         = 5;
rows         = 4;

// Inner block fitting into the rectangular bottom cutout (~13.5 x 10.5 mm)
insert_w     = 13.0;
insert_h     = 10.2;
insert_z     = 4.5;    // Protrudes into cutout toward PCB pads

// Flange resting flat against the Echo bottom base plate
flange_w     = 26.0;
flange_h     = 22.0;
flange_z     = 6.0;

// Set to 1 to only drill the 7 pins needed for 1-bit SD + UART (TX, RX, 3V, CLK, CMD, D0, GND),
// or 0 to drill all 16 safe pads (never drills the two +15V pads unless include_15v = 1!).
mode_1bit_only = 0;
include_15v    = 0;    // SAFETY: leave 0 so +15V pads cannot accidentally short

// Grid coordinates: c in [0..4] (left->right), r in [0..3] (row 1 top -> row 4 bottom)
function pad_exists(c, r) =
    // Missing center two pads (col 2 in 0-based, rows 1 & 2)
    (c == 2 && (r == 1 || r == 2)) ? false :
    // Exclude +15V pads by default (row 3, cols 0 & 1)
    (!include_15v && r == 3 && (c == 0 || c == 1)) ? false :
    // Optional minimal 1-bit SD + UART pin subset
    mode_1bit_only ? (
        (r == 0 && (c == 0 || c == 4)) ||     // UART TX, SDMMC 3V
        (r == 1 && (c == 1 || c == 4)) ||     // GND, SDMMC CLK
        (r == 2 && (c == 0 || c == 4)) ||     // UART RX, GND
        (r == 3 && (c == 2 || c == 3 || c == 4)) // CMD, D0, GND
    ) : true;

module pogo_jig() {
    difference() {
        union() {
            // Base flange (sits against Echo bottom shell)
            translate([-flange_w/2, -flange_h/2, 0])
                cube([flange_w, flange_h, flange_z]);

            // Raised alignment insert (keys into the bottom cutout around the 18 pads)
            translate([-insert_w/2, -insert_h/2, flange_z])
                cube([insert_w, insert_h, insert_z]);

            // Orientation notch on TOP edge (+Y = RESET pinhole side)
            translate([-3.0, flange_h/2 - 0.1, 0])
                cube([6.0, 2.2, flange_z]);
        }

        // Drill pogo-pin guide holes through full height
        for (r = [0 : rows - 1]) {
            for (c = [0 : cols - 1]) {
                if (pad_exists(c, r)) {
                    px = (c - (cols - 1) / 2) * pitch;
                    py = ((rows - 1) / 2 - r) * pitch; // r=0 at +Y (TOP = RESET side)
                    translate([px, py, -0.5])
                        cylinder(d = hole_d, h = flange_z + insert_z + 1.0);
                    // Slight top countersink for easier pin insertion
                    translate([px, py, -0.1])
                        cylinder(d1 = hole_d + 0.5, d2 = hole_d, h = 0.8);
                }
            }
        }

        // Embossed orientation markers on bottom face (z=0)
        translate([0, flange_h/2 - 3.2, -0.05])
            linear_extrude(0.6)
                mirror([1, 0, 0])
                    text("RESET", size = 2.6, halign = "center", valign = "center", font = "Liberation Sans:style=Bold");

        translate([0, -flange_h/2 + 3.0, -0.05])
            linear_extrude(0.6)
                mirror([1, 0, 0])
                    text("PWR", size = 2.6, halign = "center", valign = "center", font = "Liberation Sans:style=Bold");
    }
}

pogo_jig();
