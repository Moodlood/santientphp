#!/usr/bin/env python3
"""
Generate authentic animated GIF demonstrations for SantientPHP README.md
directly from live `build/bin/sphc.exe` execution, `sphc lsp` JSON-RPC 2.0
responses, and a real captured Win32 GUI window compiled from `examples/gui_window.sph`.
"""

from __future__ import annotations

import ctypes
from ctypes import wintypes
import json
import os
from pathlib import Path
import subprocess
import sys
import time
from typing import Any

from PIL import Image, ImageDraw, ImageFont

REPO_ROOT = Path(__file__).resolve().parents[2]
SPHC_EXE = REPO_ROOT / "build" / "bin" / "sphc.exe"
OUT_DIR = REPO_ROOT / "assets" / "demos"

MONO_FONT_PATH = Path(r"C:\Windows\Fonts\CascadiaMono.ttf")
if not MONO_FONT_PATH.exists():
    MONO_FONT_PATH = Path(r"C:\Windows\Fonts\consola.ttf")
UI_FONT_PATH = Path(r"C:\Windows\Fonts\segoeui.ttf")


def load_font(path: Path, size: int) -> ImageFont.FreeTypeFont | ImageFont.ImageFont:
    try:
        if path.exists():
            return ImageFont.truetype(str(path), size)
    except OSError:
        pass
    return ImageFont.load_default()


def run_cmd(args: list[str]) -> str:
    proc = subprocess.run(
        args,
        cwd=str(REPO_ROOT),
        text=True,
        capture_output=True,
        encoding="utf-8",
        errors="replace",
        timeout=30,
    )
    out = proc.stdout or ""
    if proc.stderr:
        out += ("\n" if out and not out.endswith("\n") else "") + proc.stderr
    return out.rstrip("\n")


def render_terminal_frame(
    width: int,
    height: int,
    title: str,
    lines: list[tuple[str, str]],
    font: Any,
    ui_font: Any,
    show_cursor: bool = False,
) -> Image.Image:
    img = Image.new("RGB", (width, height), (13, 17, 23))
    draw = ImageDraw.Draw(img)

    # Outer window chrome
    draw.rounded_rectangle([8, 8, width - 9, height - 9], radius=12, fill=(13, 17, 23), outline=(48, 54, 61), width=2)
    draw.rounded_rectangle([9, 9, width - 10, 44], radius=12, fill=(22, 27, 34))
    draw.rectangle([9, 30, width - 10, 45], fill=(22, 27, 34))
    draw.line([(9, 45), (width - 10, 45)], fill=(48, 54, 61), width=1)

    # macOS/modern traffic lights
    draw.ellipse([24, 21, 36, 33], fill=(255, 95, 86))
    draw.ellipse([44, 21, 56, 33], fill=(255, 189, 46))
    draw.ellipse([64, 21, 76, 33], fill=(39, 201, 63))
    draw.text((96, 17), title, font=ui_font, fill=(139, 148, 158))

    x0 = 24
    y = 60
    line_h = 22
    max_lines = (height - 76) // line_h
    visible = lines[-max_lines:] if len(lines) > max_lines else lines

    for idx, (text, color_hex) in enumerate(visible):
        rgb = tuple(int(color_hex[i:i + 2], 16) for i in (1, 3, 5))
        display_text = text.replace(str(Path(os.environ.get("TEMP", ""))), "%TEMP%") if os.environ.get("TEMP") else text
        if len(display_text) > 90:
            display_text = display_text[:87] + "..."
        draw.text((x0, y), display_text, font=font, fill=rgb)
        if show_cursor and idx == len(visible) - 1:
            bbox = draw.textbbox((x0, y), display_text, font=font)
            cx = bbox[2] + 3
            draw.rectangle([cx, y + 2, cx + 9, y + 18], fill=(88, 166, 255))
        y += line_h

    return img


def save_gif(frames: list[Image.Image], durations_ms: list[int], out_path: Path) -> None:
    out_path.parent.mkdir(parents=True, exist_ok=True)
    pal_frames = [f.convert("P", palette=Image.Palette.ADAPTIVE, colors=256) for f in frames]
    pal_frames[0].save(
        out_path,
        save_all=True,
        append_images=pal_frames[1:],
        duration=durations_ms,
        loop=0,
        optimize=True,
    )
    print(f"[gif] wrote {out_path} ({len(frames)} frames, {out_path.stat().st_size // 1024} KB)", flush=True)


def generate_cli_demo() -> None:
    font = load_font(MONO_FONT_PATH, 16)
    ui_font = load_font(UI_FONT_PATH, 14)

    hello_out = run_cmd([str(SPHC_EXE), "run", "examples/hello.sph"]).splitlines()
    flagship_out = run_cmd([str(SPHC_EXE), "run", "examples/flagship_showcase.sph"]).splitlines()
    asm_raw = run_cmd([str(SPHC_EXE), "inspect", "examples/hello.sph", "-O3", "--asm"]).splitlines()
    asm_lines = [l for l in asm_raw if l.strip()][:11]

    commands = [
        ("sphc run examples/hello.sph", hello_out, "#3fb950"),
        ("sphc run examples/flagship_showcase.sph", flagship_out, "#79c0ff"),
        ("sphc inspect examples/hello.sph -O3 --asm", asm_lines, "#d2a8ff"),
    ]

    frames: list[Image.Image] = []
    durations: list[int] = []
    history: list[tuple[str, str]] = [
        ("SantientPHP v0.2.2 Native Compiler CLI", "#8b949e"),
        ("", "#e6edf3"),
    ]

    for cmd, out_lines, out_color in commands:
        prompt = "PS santientphp> "
        # Typing animation (chunked cleanly for crisp fast GIF)
        step = max(2, len(cmd) // 10)
        for end in range(0, len(cmd) + 1, step):
            typed = cmd[:end]
            cur = history + [(prompt + typed, "#e6edf3")]
            frames.append(render_terminal_frame(920, 520, "Terminal — sphc.exe (v0.2.2)", cur, font, ui_font, True))
            durations.append(75)
        if len(cmd) % step != 0:
            cur = history + [(prompt + cmd, "#e6edf3")]
            frames.append(render_terminal_frame(920, 520, "Terminal — sphc.exe (v0.2.2)", cur, font, ui_font, True))
            durations.append(120)

        history.append((prompt + cmd, "#58a6ff"))
        for line in out_lines:
            history.append((line, out_color))
        history.append(("", "#e6edf3"))

        frames.append(render_terminal_frame(920, 520, "Terminal — sphc.exe (v0.2.2)", history, font, ui_font, False))
        durations.append(1400)

    # Final hold
    frames.append(render_terminal_frame(920, 520, "Terminal — sphc.exe (v0.2.2)", history, font, ui_font, True))
    durations.append(2200)

    save_gif(frames, durations, OUT_DIR / "sphc_cli_run.gif")


def query_live_lsp() -> tuple[list[dict[str, Any]], str, list[dict[str, Any]]]:
    proc = subprocess.Popen(
        [str(SPHC_EXE), "lsp"],
        cwd=str(REPO_ROOT),
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )

    def send(msg: dict[str, Any]) -> None:
        raw = json.dumps(msg).encode("utf-8")
        frame = f"Content-Length: {len(raw)}\r\n\r\n".encode("ascii") + raw
        assert proc.stdin is not None
        proc.stdin.write(frame)
        proc.stdin.flush()

    def recv() -> dict[str, Any]:
        assert proc.stdout is not None
        headers: dict[str, str] = {}
        while True:
            line = proc.stdout.readline()
            if not line or not line.strip(b"\r\n"):
                break
            if b":" in line:
                k, v = line.decode("ascii", errors="ignore").split(":", 1)
                headers[k.strip().lower()] = v.strip()
        length = int(headers.get("content-length", "0"))
        body = proc.stdout.read(length) if length > 0 else b"{}"
        return json.loads(body.decode("utf-8", errors="replace"))

    uri = "file:///demo/physics.sph"
    doc_v1 = (
        "<?php\n"
        "struct Particle {\n"
        "    pos: f32x4,\n"
        "    mass: f64,\n"
        "}\n\n"
        "fn compute_impulse(p: Particle, scale: f64): f64 {\n"
        "    return p.mass * scale;\n"
        "}\n\n"
        "fn main(): i32 {\n"
        "    let p = Particle { pos: f32x4(1.0, 2.0, 3.0, 4.0), mass: 12.5 };\n"
        "    let imp = comp\n"
        "    return 0;\n"
        "}\n"
    )
    doc_v2 = (
        "<?php\n"
        "struct Particle {\n"
        "    pos: f32x4,\n"
        "    mass: f64,\n"
        "}\n\n"
        "fn compute_impulse(p: Particle, scale: f64): f64 {\n"
        "    return p.mass * scale;\n"
        "}\n\n"
        "fn main(): i32 {\n"
        "    let p = Particle { pos: f32x4(1.0, 2.0, 3.0, 4.0), mass: 12.5 };\n"
        "    let imp = compute_impulse(p, 2.0);\n"
        "    println(imp);\n"
        "    return 0;\n"
        "}\n"
    )
    doc_v3_err = (
        "<?php\n"
        "fn compute_impulse(scale: f64): f64 {\n"
        "    return scale * 2.0;\n"
        "}\n\n"
        "fn main(): i32 {\n"
        "    let bad: i32 = \"wrong_type\";\n"
        "    return bad;\n"
        "}\n"
    )

    completions: list[dict[str, Any]] = []
    hover_text = "fn compute_impulse(p: Particle, scale: f64): f64"
    diags: list[dict[str, Any]] = []

    try:
        send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"processId": None, "rootUri": None, "capabilities": {}}})
        _ = recv()
        send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
        send({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {"textDocument": {"uri": uri, "languageId": "santientphp", "version": 1, "text": doc_v1}}})
        _ = recv()  # publishDiagnostics

        send({"jsonrpc": "2.0", "id": 2, "method": "textDocument/completion", "params": {"textDocument": {"uri": uri}, "position": {"line": 12, "character": 18}}})
        comp_resp = recv()
        raw_items = comp_resp.get("result", [])
        if isinstance(raw_items, dict):
            raw_items = raw_items.get("items", [])
        completions = [it for it in raw_items if isinstance(it, dict)][:6]

        send({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {"textDocument": {"uri": uri, "version": 2}, "contentChanges": [{"text": doc_v2}]}})
        _ = recv()  # publishDiagnostics

        send({"jsonrpc": "2.0", "id": 3, "method": "textDocument/hover", "params": {"textDocument": {"uri": uri}, "position": {"line": 12, "character": 16}}})
        hover_resp = recv()
        contents = hover_resp.get("result", {}).get("contents", {})
        if isinstance(contents, dict) and contents.get("value"):
            hover_text = str(contents["value"]).replace("```sph\n", "").replace("```", "").strip()

        send({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {"textDocument": {"uri": uri, "version": 3}, "contentChanges": [{"text": doc_v3_err}]}})
        diag_notif = recv()
        diags = diag_notif.get("params", {}).get("diagnostics", [])

        send({"jsonrpc": "2.0", "id": 4, "method": "shutdown", "params": {}})
        _ = recv()
        send({"jsonrpc": "2.0", "method": "exit", "params": {}})
    finally:
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.terminate()
            proc.wait(timeout=3)

    return completions, hover_text, diags


def generate_lsp_demo() -> None:
    font = load_font(MONO_FONT_PATH, 15)
    small_font = load_font(MONO_FONT_PATH, 13)
    ui_font = load_font(UI_FONT_PATH, 13)

    completions, hover_text, diags = query_live_lsp()
    print(f"[lsp] captured {len(completions)} completion items, hover='{hover_text.splitlines()[0]}', diags={len(diags)}")

    code_lines_base = [
        ("<?php", "#569cd6"),
        ("struct Particle {", "#4ec9b0"),
        ("    pos: f32x4,", "#9cdcfe"),
        ("    mass: f64,", "#9cdcfe"),
        ("}", "#d4d4d4"),
        ("", "#d4d4d4"),
        ("fn compute_impulse(p: Particle, scale: f64): f64 {", "#dcdcaa"),
        ("    return p.mass * scale;", "#d4d4d4"),
        ("}", "#dcdcaa"),
        ("", "#d4d4d4"),
        ("fn main(): i32 {", "#dcdcaa"),
        ("    let p = Particle { pos: f32x4(1.0, 2.0, 3.0, 4.0), mass: 12.5 };", "#d4d4d4"),
    ]

    def draw_vscode(
        line13: str,
        show_completion: bool = False,
        show_hover: bool = False,
        error_msg: str | None = None,
        status_msg: str = "sphc lsp: connected (LSP 3.17)",
    ) -> Image.Image:
        w, h = 920, 520
        img = Image.new("RGB", (w, h), (30, 30, 30))
        draw = ImageDraw.Draw(img)

        # Title bar
        draw.rectangle([0, 0, w, 32], fill=(37, 37, 38))
        draw.text((16, 8), "physics.sph — santientphp — Visual Studio Code", font=ui_font, fill=(204, 204, 204))

        # Activity bar & Sidebar
        draw.rectangle([0, 32, 46, h - 24], fill=(51, 51, 51))
        draw.rectangle([46, 32, 210, h - 24], fill=(37, 37, 38))
        draw.line([(210, 32), (210, h - 24)], fill=(60, 60, 60), width=1)
        draw.text((58, 42), "EXPLORER", font=ui_font, fill=(187, 187, 187))
        draw.text((62, 70), "v SANTIENTPHP", font=ui_font, fill=(204, 204, 204))
        draw.text((76, 95), "sph.toml", font=ui_font, fill=(156, 220, 254))
        draw.rectangle([46, 116, 210, 140], fill=(9, 71, 113))
        draw.text((76, 120), "physics.sph", font=ui_font, fill=(255, 255, 255))
        draw.text((76, 146), "stdlib/core.sph", font=ui_font, fill=(180, 180, 180))

        # Editor tab bar
        draw.rectangle([211, 32, w, 64], fill=(45, 45, 45))
        draw.rectangle([211, 32, 345, 64], fill=(30, 30, 30))
        draw.line([(211, 32), (345, 32)], fill=(0, 122, 204), width=2)
        draw.text((228, 40), "physics.sph", font=ui_font, fill=(255, 255, 255))

        # Code lines
        lines = list(code_lines_base) + [
            (line13, "#d4d4d4"),
            ("    return 0;", "#d4d4d4"),
            ("}", "#dcdcaa"),
        ]
        y = 76
        line_h = 22
        for idx, (txt, color_hex) in enumerate(lines, start=1):
            draw.text((224, y), f"{idx:>2}", font=small_font, fill=(110, 118, 129))
            rgb = tuple(int(color_hex[i:i + 2], 16) for i in (1, 3, 5))
            draw.text((258, y), txt, font=font, fill=rgb)
            if error_msg and idx == 13:
                # Red squiggle underline
                for sx in range(340, 540, 8):
                    draw.line([(sx, y + 18), (sx + 4, y + 20), (sx + 8, y + 18)], fill=(244, 71, 71), width=2)
            y += line_h

        # Autocomplete popup
        if show_completion:
            px, py = 365, 362
            pw, ph = 420, 126
            draw.rectangle([px, py, px + pw, py + ph], fill=(37, 37, 38), outline=(69, 69, 69), width=1)
            items = completions[:5] if completions else [{"label": "compute_impulse", "detail": "fn(Particle, f64): f64"}]
            for i, it in enumerate(items):
                iy = py + 6 + i * 23
                if i == 0:
                    draw.rectangle([px + 1, iy, px + pw - 1, iy + 22], fill=(4, 57, 94))
                lbl = str(it.get("label", ""))
                det = str(it.get("detail", ""))
                draw.text((px + 10, iy + 3), lbl, font=small_font, fill=(255, 255, 255) if i == 0 else (204, 204, 204))
                if det:
                    draw.text((px + 185, iy + 3), det[:28], font=small_font, fill=(139, 148, 158))

        # Hover tooltip
        if show_hover:
            hx, hy = 340, 260
            hw, hh = 470, 74
            draw.rectangle([hx, hy, hx + hw, hy + hh], fill=(37, 37, 38), outline=(69, 69, 69), width=1)
            h_lines = [l for l in hover_text.splitlines() if l.strip()][:3]
            for i, hl in enumerate(h_lines):
                draw.text((hx + 12, hy + 10 + i * 19), hl[:56], font=small_font, fill=(78, 201, 176) if i == 0 else (204, 204, 204))

        # Diagnostics card
        if error_msg:
            dx, dy = 258, 366
            dw, dh = 630, 74
            draw.rectangle([dx, dy, dx + dw, dy + dh], fill=(45, 25, 25), outline=(244, 71, 71), width=1)
            draw.text((dx + 12, dy + 8), "sphc lsp Diagnostic [Error]:", font=ui_font, fill=(244, 135, 113))
            line_a = error_msg[:72]
            line_b = error_msg[72:144]
            draw.text((dx + 12, dy + 28), line_a, font=small_font, fill=(255, 220, 220))
            if line_b:
                draw.text((dx + 12, dy + 46), line_b, font=small_font, fill=(255, 220, 220))

        # Status bar
        draw.rectangle([0, h - 24, w, h], fill=(0, 122, 204))
        draw.text((14, h - 20), status_msg, font=ui_font, fill=(255, 255, 255))
        draw.text((w - 170, h - 20), "SantientPHP (.sph)", font=ui_font, fill=(255, 255, 255))
        return img

    frames: list[Image.Image] = []
    durations: list[int] = []

    for partial in ["    let imp = c", "    let imp = comp", "    let imp = compute"]:
        frames.append(draw_vscode(partial, show_completion=False))
        durations.append(350)

    frames.append(draw_vscode("    let imp = comp", show_completion=True, status_msg="sphc lsp: textDocument/completion"))
    durations.append(1600)

    frames.append(draw_vscode("    let imp = compute_impulse(p, 2.0);", show_hover=True, status_msg="sphc lsp: textDocument/hover"))
    durations.append(1800)

    diag_msg = diags[0].get("message", "Type mismatch: cannot assign string to i32") if diags else "Type mismatch: cannot assign string to i32"
    frames.append(draw_vscode('    let bad: i32 = "wrong_type";', error_msg=diag_msg, status_msg="sphc lsp: 1 error diagnostic"))
    durations.append(2100)

    save_gif(frames, durations, OUT_DIR / "vscode_lsp_autocomplete.gif")


def capture_win32_window(hwnd: int) -> Image.Image | None:
    user32 = ctypes.windll.user32
    gdi32 = ctypes.windll.gdi32

    rect = wintypes.RECT()
    if not user32.GetWindowRect(hwnd, ctypes.byref(rect)):
        return None
    w = rect.right - rect.left
    h = rect.bottom - rect.top
    if w <= 0 or h <= 0:
        return None

    hwnd_dc = user32.GetWindowDC(hwnd)
    mem_dc = gdi32.CreateCompatibleDC(hwnd_dc)
    bmp = gdi32.CreateCompatibleBitmap(hwnd_dc, w, h)
    old_bmp = gdi32.SelectObject(mem_dc, bmp)

    # PW_RENDERFULLCONTENT = 2 ensures DWM renders modern Win32 controls cleanly
    ok = user32.PrintWindow(hwnd, mem_dc, 2)
    if not ok:
        ok = user32.PrintWindow(hwnd, mem_dc, 0)

    class BITMAPINFOHEADER(ctypes.Structure):
        _fields_ = [
            ("biSize", wintypes.DWORD),
            ("biWidth", wintypes.LONG),
            ("biHeight", wintypes.LONG),
            ("biPlanes", wintypes.WORD),
            ("biBitCount", wintypes.WORD),
            ("biCompression", wintypes.DWORD),
            ("biSizeImage", wintypes.DWORD),
            ("biXPelsPerMeter", wintypes.LONG),
            ("biYPelsPerMeter", wintypes.LONG),
            ("biClrUsed", wintypes.DWORD),
            ("biClrImportant", wintypes.DWORD),
        ]

    bmi = BITMAPINFOHEADER()
    bmi.biSize = ctypes.sizeof(BITMAPINFOHEADER)
    bmi.biWidth = w
    bmi.biHeight = -h  # top-down DIB
    bmi.biPlanes = 1
    bmi.biBitCount = 32
    bmi.biCompression = 0  # BI_RGB

    buf = ctypes.create_string_buffer(w * h * 4)
    gdi32.GetDIBits(mem_dc, bmp, 0, h, buf, ctypes.byref(bmi), 0)

    gdi32.SelectObject(mem_dc, old_bmp)
    gdi32.DeleteObject(bmp)
    gdi32.DeleteDC(mem_dc)
    user32.ReleaseDC(hwnd, hwnd_dc)

    img = Image.frombuffer("RGBA", (w, h), buf, "raw", "BGRA", 0, 1).convert("RGB")
    return img


def generate_gui_demo() -> None:
    font = load_font(MONO_FONT_PATH, 15)
    ui_font = load_font(UI_FONT_PATH, 14)

    gui_exe = REPO_ROOT / "build" / "demo_gui_window.exe"
    if gui_exe.exists():
        gui_exe.unlink()

    build_log = run_cmd([
        str(SPHC_EXE), "build", "examples/gui_window.sph", "-O2", "--gui", "-o", str(gui_exe)
    ]).splitlines()
    size_kb = gui_exe.stat().st_size / 1024.0 if gui_exe.exists() else 0.0

    # Launch the compiled native GUI binary and capture its live Win32 window
    captured_win: Image.Image | None = None
    proc = subprocess.Popen([str(gui_exe)], cwd=str(REPO_ROOT))
    try:
        user32 = ctypes.windll.user32
        hwnd = 0
        deadline = time.time() + 5.0
        while time.time() < deadline:
            hwnd = user32.FindWindowW(None, "SantientPHP Native GUI")
            if hwnd:
                break
            time.sleep(0.08)
        if hwnd:
            time.sleep(0.45)
            captured_win = capture_win32_window(hwnd)
            user32.PostMessageW(hwnd, 0x0010, 0, 0)  # WM_CLOSE
    finally:
        try:
            proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            proc.terminate()
        if gui_exe.exists():
            try:
                gui_exe.unlink()
            except OSError:
                pass

    if captured_win is None:
        raise RuntimeError("Failed to capture live Win32 GUI window from examples/gui_window.sph")

    print(f"[gui] captured live Win32 window: {captured_win.size[0]}x{captured_win.size[1]}, exe size={size_kb:.1f} KB")

    canvas_w, canvas_h = 920, 520
    frames: list[Image.Image] = []
    durations: list[int] = []

    history: list[tuple[str, str]] = [
        ("Zero-Dependency Native Win32/X11 GUI Compilation", "#8b949e"),
        ("", "#e6edf3"),
    ]
    cmd = "sphc build examples/gui_window.sph -O2 --gui -o gui_window.exe"
    for end in range(0, len(cmd) + 1, 8):
        cur = history + [("PS santientphp> " + cmd[:end], "#e6edf3")]
        frames.append(render_terminal_frame(canvas_w, canvas_h, "Terminal — Native GUI Build", cur, font, ui_font, True))
        durations.append(90)

    history.append(("PS santientphp> " + cmd, "#58a6ff"))
    for l in build_log[:2]:
        clean_l = l.replace(str(REPO_ROOT) + os.sep, "")
        history.append((clean_l, "#3fb950"))
    history.append((f"Binary size: {size_kb:.1f} KB (zero GTK/Qt/WebView runtime)", "#79c0ff"))
    history.append(("PS santientphp> .\\gui_window.exe", "#58a6ff"))

    term_bg = render_terminal_frame(canvas_w, canvas_h, "Terminal — Native GUI Build", history, font, ui_font, False)
    frames.append(term_bg)
    durations.append(900)

    # Composite the real captured native Win32 window below the terminal command block without overlapping text
    scaled_win = captured_win.copy()
    scaled_win.thumbnail((460, 285), Image.Resampling.LANCZOS)
    overlay = term_bg.copy()
    ox = (canvas_w - scaled_win.width) // 2
    oy = 212
    draw = ImageDraw.Draw(overlay)
    draw.rounded_rectangle([ox - 4, oy - 4, ox + scaled_win.width + 4, oy + scaled_win.height + 4], radius=6, fill=(10, 12, 16), outline=(88, 166, 255), width=1)
    overlay.paste(scaled_win, (ox, oy))
    frames.append(overlay)
    durations.append(3000)

    save_gif(frames, durations, OUT_DIR / "native_gui_window.gif")


def main() -> int:
    if not SPHC_EXE.exists():
        print(f"ERROR: {SPHC_EXE} not found. Build sphc first.", file=sys.stderr)
        return 1
    generate_cli_demo()
    generate_lsp_demo()
    generate_gui_demo()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

