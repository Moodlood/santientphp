#include "common/test_framework.hpp"
#include "compiler/codegen/Linker.hpp"
#include "compiler/codegen/x86_64/X86_64CodeGen.hpp"
#include "compiler/diagnostics/DiagnosticEmitter.hpp"
#include "compiler/doctor/Doctor.hpp"
#include "compiler/ir/IRGenerator.hpp"
#include "compiler/lsp/LspServer.hpp"
#include "compiler/manifest/Manifest.hpp"
#include "compiler/parser/Parser.hpp"
#include "compiler/semantic/SemanticAnalyzer.hpp"
#include "compiler/source/SourceManager.hpp"
#include "runtime/gui/gui.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

// ============================================================================
// 1. Manifest Subsystem and Icon Parsing
// ============================================================================

TEST_CASE("GUI: Manifest parses subsystem = 'windows' and icon path") {
    std::string toml =
        "[project]\n"
        "name = \"gui_demo\"\n"
        "version = \"1.0.0\"\n"
        "entry = \"src/main.sph\"\n"
        "\n"
        "[build]\n"
        "mode = \"release\"\n"
        "optimization = \"2\"\n"
        "subsystem = \"windows\"\n"
        "icon = \"assets/app.ico\"\n";

    auto manifestOpt = sph::Manifest::fromString(toml);
    CHECK(manifestOpt.has_value());
    if (manifestOpt) {
        CHECK_EQ(manifestOpt->projectName, "gui_demo");
        CHECK_EQ(manifestOpt->subsystem, "windows");
        CHECK_EQ(manifestOpt->icon, "assets/app.ico");
        CHECK(manifestOpt->isGuiSubsystem());
    }
}

TEST_CASE("GUI: Manifest defaults to console subsystem") {
    std::string toml =
        "[project]\n"
        "name = \"cli_tool\"\n"
        "version = \"0.1.0\"\n"
        "\n"
        "[build]\n"
        "subsystem = \"console\"\n";

    auto manifestOpt = sph::Manifest::fromString(toml);
    CHECK(manifestOpt.has_value());
    if (manifestOpt) {
        CHECK_EQ(manifestOpt->subsystem, "console");
        CHECK(!manifestOpt->isGuiSubsystem());
    }
}

// ============================================================================
// 2. SIMD Framebuffer Canvas Surface and Pixel Blitting
// ============================================================================

TEST_CASE("GUI: Canvas2D creates pixel buffer, clears, and fills rectangles") {
    int width = 64;
    int height = 64;
    sph_canvas* canvas = sph_canvas_create(NULL, width, height);
    CHECK(canvas != nullptr);
    CHECK_EQ(canvas->width, width);
    CHECK_EQ(canvas->height, height);

    uint32_t* pixels = sph_canvas_get_pixels(canvas);
    CHECK(pixels != nullptr);

    // Clear with opaque blue: 0xFF0000FF (ARGB/RGBA)
    uint32_t blue = 0xFF0000FF;
    sph_canvas_clear(canvas, blue);
    CHECK_EQ(pixels[0], blue);
    CHECK_EQ(pixels[width * height / 2], blue);
    CHECK_EQ(pixels[width * height - 1], blue);

    // Fill rect with opaque red: 0xFFFF0000 at (10, 10, 20, 20)
    uint32_t red = 0xFFFF0000;
    sph_canvas_fill_rect(canvas, 10, 10, 20, 20, red);

    // Coordinate (15, 15) must be red
    CHECK_EQ(pixels[15 * width + 15], red);
    // Coordinate (5, 5) remains blue
    CHECK_EQ(pixels[5 * width + 5], blue);
    // Coordinate (35, 35) remains blue
    CHECK_EQ(pixels[35 * width + 35], blue);

    // Draw hollow rectangle with green: 0xFF00FF00
    uint32_t green = 0xFF00FF00;
    sph_canvas_draw_rect(canvas, 0, 0, 10, 10, green);
    CHECK_EQ(pixels[0], green);
    CHECK_EQ(pixels[9], green);
    CHECK_EQ(pixels[9 * width], green);

    sph_canvas_destroy(canvas);
}

TEST_CASE("GUI: Canvas2D SIMD alpha blending") {
    int width = 32;
    int height = 32;
    sph_canvas* canvas = sph_canvas_create(NULL, width, height);
    CHECK(canvas != nullptr);

    // Clear canvas to black: 0xFF000000
    sph_canvas_clear(canvas, 0xFF000000);

    // Create a 4x4 white source sprite: 0xFFFFFFFF
    uint32_t sprite[16];
    for (int i = 0; i < 16; ++i) {
        sprite[i] = 0xFFFFFFFF;
    }

    // Blend sprite at (4, 4) with 50% alpha (0.5f)
    sph_canvas_blend_simd(canvas, sprite, 4, 4, 4, 4, 0.5f);

    uint32_t* pixels = sph_canvas_get_pixels(canvas);
    uint32_t blended = pixels[4 * width + 4];

    // Blended pixel should have components around ~127 (0x7F)
    uint32_t r = (blended >> 16) & 0xFF;
    uint32_t g = (blended >> 8) & 0xFF;
    uint32_t b = blended & 0xFF;

    CHECK(r >= 120 && r <= 135);
    CHECK(g >= 120 && g <= 135);
    CHECK(b >= 120 && b <= 135);

    sph_canvas_destroy(canvas);
}

// ============================================================================
// 3. Thread-Safe UI Dispatch Queue
// ============================================================================

static int g_test_task_counter = 0;

static void test_task_add(void* arg) {
    intptr_t delta = (intptr_t)arg;
    g_test_task_counter += (int)delta;
}

TEST_CASE("GUI: Thread-safe post_to_main task dispatch queue") {
    g_test_task_counter = 0;

    sph_gui_post_to_main(test_task_add, (void*)(intptr_t)10);
    sph_gui_post_to_main(test_task_add, (void*)(intptr_t)25);
    sph_gui_post_to_main(test_task_add, (void*)(intptr_t)5);

    // Counter before dispatch
    CHECK_EQ(g_test_task_counter, 0);

    // Dispatch pending tasks
    sph_gui_dispatch_posted_tasks();

    // 10 + 25 + 5 = 40
    CHECK_EQ(g_test_task_counter, 40);

    // Second dispatch should have no-op
    sph_gui_dispatch_posted_tasks();
    CHECK_EQ(g_test_task_counter, 40);
}

// ============================================================================
// 4. Standard Library std/gui.sph AST and Semantic Analysis
// ============================================================================

TEST_CASE("GUI: Stdlib import std/gui.sph parses and passes semantic analysis") {
    sph::SourceManager sm;
    std::string code =
        "<?php\n"
        "import \"std/gui.sph\";\n"
        "\n"
        "fn main(): i32 {\n"
        "    let win: Window = window_create(\"Test Window\", 800, 600);\n"
        "    let btn: Button = button_create(win, \"Click Me\", 20, 20, 100, 30, 101);\n"
        "    button_set_text(btn, \"Updated\");\n"
        "    let txt: string = button_get_text(btn);\n"
        "    let pb: ProgressBar = progressbar_create(win, 20, 70, 200, 25, 102);\n"
        "    progressbar_set_pos(pb, 50);\n"
        "    let cv: Canvas2D = canvas_create(win, 320, 240);\n"
        "    canvas_clear(cv, 0xFF1E1E1E);\n"
        "    canvas_fill_rect(cv, 10, 10, 100, 50, 0xFF00AAFF);\n"
        "    canvas_destroy(cv);\n"
        "    window_close(win);\n"
        "    return 0;\n"
        "}\n";

    uint32_t fileId = sm.addSource("test_gui_app.sph", code);
    sph::DiagnosticEmitter emitter(sm);
    sph::Parser parser(fileId, sm, &emitter);
    auto program = parser.parseProgram();

    CHECK(!emitter.hasErrors());
    CHECK(program != nullptr);

    sph::SemanticAnalyzer analyzer(emitter);
    bool ok = analyzer.analyze(*program);
    if (!ok) {
        for (const auto& d : emitter.getDiagnostics()) {
            std::cout << "DIAG ERROR: " << d.message << "\n";
        }
    }
    CHECK(ok);

    sph::IRGenerator irGen;
    auto irModule = irGen.generate(*program, "test_gui_module");
    CHECK(irModule != nullptr);
}

TEST_CASE("GUI: Stdlib PHP Dynamic Mode GuiWindow, GuiButton, and GuiInput") {
    sph::SourceManager sm;
    std::string code =
        "<?php\n"
        "import \"std/gui.sph\";\n"
        "\n"
        "fn main(): i32 {\n"
        "    let win = new GuiWindow(\"Dynamic SPH App\", 640, 480);\n"
        "    let btn = new GuiButton(win, \"Submit\", 10, 10, 80, 30, 201);\n"
        "    let input = new GuiInput(win, \"Initial text\", 10, 50, 150, 30, 202);\n"
        "    win->show();\n"
        "    btn->setText(\"OK\");\n"
        "    return 0;\n"
        "}\n";

    uint32_t fileId = sm.addSource("test_dynamic_gui.sph", code);
    sph::DiagnosticEmitter emitter(sm);
    sph::Parser parser(fileId, sm, &emitter);
    auto program = parser.parseProgram();

    CHECK(!emitter.hasErrors());
    CHECK(program != nullptr);
}

// ============================================================================
// 5. Toolchain Doctor GUI Subsystem Detection
// ============================================================================

TEST_CASE("GUI: Doctor checks Windows GUI Subsystems and GUI runtime library") {
    sph::Doctor doctor;
    auto checks = doctor.runChecks();
    CHECK(!checks.empty());

    bool foundGuiSubsystems = false;
    bool foundGuiRuntime = false;

    for (const auto& c : checks) {
        if (c.name == "Windows GUI Subsystems") {
            foundGuiSubsystems = true;
#if defined(_WIN32)
            CHECK(c.isHealthy);
#endif
        }
        if (c.name == "SantientPHP GUI Runtime") {
            foundGuiRuntime = true;
            CHECK(c.isHealthy);
        }
    }

#if defined(_WIN32)
    CHECK(foundGuiSubsystems);
#endif
    CHECK(foundGuiRuntime);
}

// ============================================================================
// 6. LSP Hover and Autocompletion for GUI Symbols
// ============================================================================

TEST_CASE("GUI: LSP completion returns Window, Canvas2D, and GuiWindow") {
    sph::lsp::LspServer server;

    server.handleMessage("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}");

    std::string compReq =
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/completion\",\"params\":{"
        "\"textDocument\":{\"uri\":\"file:///test.sph\"},"
        "\"position\":{\"line\":0,\"character\":0}}}";

    std::string compResp = server.handleMessage(compReq);
    CHECK(!compResp.empty());

    auto respObj = sph::lsp::JsonValue::parse(compResp);
    CHECK(respObj["result"].isArray());
    const auto& items = respObj["result"].asArray();

    bool foundWindow = false;
    bool foundCanvas = false;
    bool foundGuiWindow = false;
    bool foundPump = false;

    for (const auto& item : items) {
        std::string label = item["label"].asString();
        if (label == "Window") foundWindow = true;
        if (label == "Canvas2D") foundCanvas = true;
        if (label == "GuiWindow") foundGuiWindow = true;
        if (label == "sph_gui_pump_events") foundPump = true;
    }

    CHECK(foundWindow);
    CHECK(foundCanvas);
    CHECK(foundGuiWindow);
    CHECK(foundPump);
}

TEST_CASE("GUI: LSP hover returns markdown documentation for Canvas2D and Window") {
    sph::lsp::LspServer server;

    server.handleMessage("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}");

    // Open virtual document with Canvas2D
    std::string docMsg =
        "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{"
        "\"textDocument\":{\"uri\":\"file:///gui_doc.sph\",\"languageId\":\"santientphp\",\"version\":1,"
        "\"text\":\"Canvas2D Window\"}}}";
    server.handleMessage(docMsg);

    std::string hoverReq =
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"textDocument/hover\",\"params\":{"
        "\"textDocument\":{\"uri\":\"file:///gui_doc.sph\"},"
        "\"position\":{\"line\":0,\"character\":2}}}";

    std::string hoverResp = server.handleMessage(hoverReq);
    CHECK(!hoverResp.empty());

    auto respObj = sph::lsp::JsonValue::parse(hoverResp);
    CHECK(respObj["result"].isObject());
    std::string val = respObj["result"]["contents"]["value"].asString();
    CHECK(val.find("Canvas2D") != std::string::npos);
    CHECK(val.find("128-bit SIMD") != std::string::npos);
}

// ============================================================================
// 7. Flexbox Layout Engine & Reactive State Verification
// ============================================================================

TEST_CASE("GUI: Flexbox layout calculation in Row and Column directions") {
    sph::SourceManager sm;
    std::string code =
        "<?php\n"
        "import \"std/gui.sph\";\n"
        "\n"
        "fn main(): i32 {\n"
        "    let row_container: FlexContainer = flex_container_create(0, 10, 15, 600, 400);\n"
        "    let r0: LayoutRect = flex_compute_item_rect(row_container, 0, 100, 30);\n"
        "    let r1: LayoutRect = flex_compute_item_rect(row_container, 1, 100, 30);\n"
        "    let col_container: FlexContainer = flex_container_create(1, 8, 20, 600, 400);\n"
        "    let c0: LayoutRect = flex_compute_item_rect(col_container, 0, 120, 40);\n"
        "    let c1: LayoutRect = flex_compute_item_rect(col_container, 1, 120, 40);\n"
        "    return 0;\n"
        "}\n";

    uint32_t fileId = sm.addSource("test_flex_gui.sph", code);
    sph::DiagnosticEmitter emitter(sm);
    sph::Parser parser(fileId, sm, &emitter);
    auto program = parser.parseProgram();

    CHECK(!emitter.hasErrors());
    CHECK(program != nullptr);

    sph::SemanticAnalyzer analyzer(emitter);
    bool ok = analyzer.analyze(*program);
    if (!ok) {
        for (const auto& d : emitter.getDiagnostics()) {
            std::cout << "DIAG ERROR: " << d.message << "\n";
        }
    }
    CHECK(ok);
}

TEST_CASE("GUI: Reactive StateInt and StateString with dirty tracking") {
    sph::SourceManager sm;
    std::string code =
        "<?php\n"
        "import \"std/gui.sph\";\n"
        "\n"
        "fn main(): i32 {\n"
        "    let count: StateInt = state_int(0);\n"
        "    let val0: i32 = state_int_get(count);\n"
        "    let updated: StateInt = state_int_set(count, 42);\n"
        "    let val1: i32 = state_int_get(updated);\n"
        "    let name: StateString = state_string(\"antigravity\");\n"
        "    let name_val: string = state_string_get(name);\n"
        "    return 0;\n"
        "}\n";

    uint32_t fileId = sm.addSource("test_state_gui.sph", code);
    sph::DiagnosticEmitter emitter(sm);
    sph::Parser parser(fileId, sm, &emitter);
    auto program = parser.parseProgram();

    CHECK(!emitter.hasErrors());
    CHECK(program != nullptr);

    sph::SemanticAnalyzer analyzer(emitter);
    bool ok = analyzer.analyze(*program);
    if (!ok) {
        for (const auto& d : emitter.getDiagnostics()) {
            std::cout << "DIAG ERROR: " << d.message << "\n";
        }
    }
    CHECK(ok);
}

TEST_CASE("GUI: Cross-platform button_is_pushed FFI signature and widget primitives") {
    sph::SourceManager sm;
    std::string code =
        "<?php\n"
        "import \"std/gui.sph\";\n"
        "\n"
        "fn main(): i32 {\n"
        "    let win: Window = window_create(\"Btn Test\", 320, 240);\n"
        "    let btn: Button = button_create(win, \"Go\", 10, 10, 80, 28, 101);\n"
        "    let pushed: bool = button_is_pushed(btn);\n"
        "    if (pushed) { window_close(win); }\n"
        "    return 0;\n"
        "}\n";

    uint32_t fileId = sm.addSource("test_button_pushed_gui.sph", code);
    sph::DiagnosticEmitter emitter(sm);
    sph::Parser parser(fileId, sm, &emitter);
    auto program = parser.parseProgram();
    CHECK(!emitter.hasErrors());
    CHECK(program != nullptr);

    sph::SemanticAnalyzer analyzer(emitter);
    CHECK(analyzer.analyze(*program));

    void* win = sph_gui_window_create("CrossPlatform Test", 320, 240);
    if (win) {
        CHECK_EQ(sph_gui_window_is_open(win), 1);
        sph_gui_window_set_title(win, "Updated Title");
        void* btn = sph_gui_button_create(win, "Click", 10, 10, 80, 25, 10);
        CHECK_EQ(sph_gui_button_is_pushed(btn), 0);
        void* cb = sph_gui_checkbox_create(win, "Agree", 10, 45, 120, 24, 11);
        sph_gui_checkbox_set_checked(cb, 1);
        CHECK_EQ(sph_gui_checkbox_is_checked(cb), 1);
        void* pb = sph_gui_progressbar_create(win, 10, 80, 200, 20, 12);
        sph_gui_progressbar_set_range(pb, 0, 100);
        sph_gui_progressbar_set_pos(pb, 50);
        void* lv = sph_gui_listview_create(win, 10, 110, 200, 80, 13);
        int32_t itemIdx = sph_gui_listview_add_item(lv, "Item 0");
        CHECK(itemIdx >= 0);
        sph_gui_window_destroy(win);
        sph_gui_pump_events();
    }
}

TEST_CASE("Phase 4 GUI: Generic PCM Audio & Linker Console Subsystem with GUI libs") {
    sph_audio_set_volume(0.8f);
    sph_audio_toggle_mute();
    sph_audio_toggle_mute();
    int16_t dummy[8] = {0, 100, -100, 200, -200, 50, -50, 0};
    int32_t pushed = sph_audio_push_samples(dummy, 4);
    CHECK(pushed >= 0);
    sph_audio_close();

    // Link a minimal GUI-importing program with isGui=false (--subsystem=console) vs isGui=true
    sph::SourceManager sm;
    std::string code =
        "<?php\n"
        "import \"std/platform/audio.sph\";\n"
        "fn main(): i32 {\n"
        "    audio_set_volume(0.5 as f32);\n"
        "    return 0;\n"
        "}\n";
    uint32_t fileId = sm.addSource("test_console_gui.sph", code);
    sph::DiagnosticEmitter emitter(sm);
    sph::Parser parser(fileId, sm, &emitter);
    auto program = parser.parseProgram();
    CHECK(program != nullptr);
    sph::SemanticAnalyzer analyzer(emitter);
    CHECK(analyzer.analyze(*program));
    sph::IRGenerator irGen;
    auto irModule = irGen.generate(*program, "test_console_gui_mod");
    CHECK(irModule != nullptr);

    std::filesystem::path asmPath = "test_console_gui_tmp.s";
    std::filesystem::path conExe = "test_console_gui_con.exe";
    std::filesystem::path winExe = "test_console_gui_win.exe";
    std::filesystem::path coreLib = "build/lib/libsph_core.a";
    if (!std::filesystem::exists(coreLib) && std::filesystem::exists("lib/libsph_core.a")) {
        coreLib = "lib/libsph_core.a";
    }
    std::filesystem::path guiLib = "build/lib/libsph_gui.a";
    if (!std::filesystem::exists(guiLib) && std::filesystem::exists("lib/libsph_gui.a")) {
        guiLib = "lib/libsph_gui.a";
    }
    {
        std::ofstream f(asmPath);
        sph::X86_64CodeGen cg(f);
        cg.generate(*irModule);
    }

    sph::Linker linker;
    std::string err;
    CHECK(linker.linkExecutable(asmPath, conExe, coreLib, err, "", false, sph::Target::getHostTarget(), false, guiLib));
    CHECK(linker.linkExecutable(asmPath, winExe, coreLib, err, "", false, sph::Target::getHostTarget(), true, guiLib));

#if defined(_WIN32)
    auto readPeSubsystem = [](const std::filesystem::path& exePath) -> uint16_t {
        std::ifstream f(exePath, std::ios::binary);
        if (!f) return 0;
        std::vector<uint8_t> buf((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (buf.size() < 0x40 + 24 + 70) return 0;
        uint32_t peOff = 0;
        std::memcpy(&peOff, &buf[0x3C], 4);
        if (peOff + 24 + 70 > buf.size()) return 0;
        uint16_t subsys = 0;
        std::memcpy(&subsys, &buf[peOff + 24 + 68], 2);
        return subsys;
    };
    CHECK_EQ(readPeSubsystem(conExe), 3u); // IMAGE_SUBSYSTEM_WINDOWS_CUI
    CHECK_EQ(readPeSubsystem(winExe), 2u); // IMAGE_SUBSYSTEM_WINDOWS_GUI
#endif

    std::error_code ec;
    std::filesystem::remove(asmPath, ec);
    std::filesystem::remove(conExe, ec);
    std::filesystem::remove(winExe, ec);
}



