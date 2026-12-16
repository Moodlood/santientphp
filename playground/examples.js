export const PLAYGROUND_PRESETS = [
  {
    id: 'hello',
    label: 'hello.sph (Quick Start)',
    optLevel: 2,
    target: 'x86_64-linux',
    dynamicMode: false,
    description: 'Functions, deterministic type inference, and native println().',
    code: `<?php

fn add(a: i32, b: i32): i32 {
    return a + b;
}

fn main(): i32 {
    let first: i32 = 100;
    let second: i32 = 200;
    let result = add(first, second);

    println(result);
    return 0;
}
`
  },
  {
    id: 'flagship',
    label: 'flagship_showcase.sph (SIMD + Structs + Enums)',
    optLevel: 3,
    target: 'x86_64-linux',
    dynamicMode: false,
    description: 'Value structs, enums, and 128-bit hardware f32x4 SIMD vectors.',
    code: `<?php

struct CelestialVector {
    x: i32,
    y: i32,
    z: i32,
    mass: i32,
}

enum PropulsionStatus {
    Dormant,
    Ignited,
    Warp,
}

fn calculate_orbital_thrust(base_force: i32, multiplier: i32): i32 {
    return base_force * multiplier;
}

fn get_propulsion_warp_factor(status: PropulsionStatus): i32 {
    if (status == PropulsionStatus::Warp) {
        return 999;
    } else if (status == PropulsionStatus::Ignited) {
        return 100;
    }
    return 0;
}

fn demonstrate_simd_physics(): void {
    println("--- 1. 128-bit SIMD Vector Acceleration ---");
    let velocity_alpha = f32x4(10.0, 20.0, 30.0, 40.0);
    let velocity_beta = f32x4(1.5, 2.5, 3.5, 4.5);

    let combined_speed = velocity_alpha + velocity_beta;
    let energy_product = combined_speed.dot(combined_speed);

    println(combined_speed);
    println(energy_product);
}

fn demonstrate_native_structures(): void {
    println("--- 2. Native Value Structs & Layout ---");
    mut starship = CelestialVector { x: 100, y: 250, z: 500, mass: 42 };
    starship.x = starship.x + 50;

    let thrust = calculate_orbital_thrust(starship.mass, 10);
    println(starship.x);
    println(starship.y);
    println(thrust);
}

fn main(): i32 {
    println("========================================");
    println("   SantientPHP 0.2.2 Flagship Showcase  ");
    println("========================================");

    demonstrate_native_structures();
    demonstrate_simd_physics();

    println("--- 3. Native Enumerations ---");
    let status = PropulsionStatus::Warp;
    let warp_factor = get_propulsion_warp_factor(status);
    println(warp_factor);
    return 0;
}
`
  },
  {
    id: 'escape',
    label: 'Loop Escape Analysis & -O3 Codegen',
    optLevel: 3,
    target: 'x86_64-linux',
    dynamicMode: false,
    description: 'Watch EscapeAnalysisPass reuse stack slots for non-escaping Box::new in loops.',
    code: `<?php
import "std/core.sph";

struct Point {
    x: i32,
    y: i32,
}

fn main(): i32 {
    mut acc: i32 = 0;
    mut i: i32 = 0;
    while (i < 10) {
        // Non-escaping Box::new in a loop is promoted to a single stack slot at -O1+
        let p = Box::new(Point { x: i, y: i * 3 });
        acc = acc + max_i32(p.x, p.y);
        i = i + 1;
    }
    println(acc);
    return 0;
}
`
  },
  {
    id: 'dynamic',
    label: 'Dynamic PHP Compatibility Mode',
    optLevel: 2,
    target: 'x86_64-linux',
    dynamicMode: true,
    description: 'PHP-style $variables, associative arrays, string concatenation, and var_dump().',
    code: `<?php

fn main(): i32 {
    $lang = [
        "name" => "SantientPHP",
        "backend" => "x86_64 + LLVM"
    ];

    echo "Language: " . $lang["name"] . "\\n";
    echo "Backend: " . $lang["backend"] . "\\n";

    $scores = [10, 20];
    $scores[] = 30;
    echo "Total items: ", count($scores), "\\n";

    var_dump($lang);
    return 0;
}
`
  },
  {
    id: 'gui_codegen',
    label: 'Native Win32/X11 GUI (Inspect Codegen)',
    optLevel: 2,
    target: 'x86_64-windows',
    dynamicMode: false,
    description: 'Inspect Win64/SysV assembly and LLVM IR emitted for zero-dependency native GUI apps.',
    code: `<?php
import "std/gui.sph";

fn main(): i32 {
    let win: Window = window_create("SantientPHP Native GUI", 600, 400);
    let btn: Button = button_create(win, "Click Me", 30, 30, 120, 35, 101);
    let pb: ProgressBar = progressbar_create(win, 30, 90, 300, 25, 103);

    progressbar_set_range(pb, 0, 100);
    progressbar_set_pos(pb, 65);
    window_show(win);

    while (window_is_open(win)) {
        if (!gui_pump()) {
            break;
        }
    }
    return 0;
}
`
  }
];

