#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <GL/gl.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "arm_cpu.h"

// External subsystem functions
bool elf_load_app_so(ArmCPU& cpu, const char* app_so_path);
void hle_set_game_root(const char* root);
void hle_advance_virtual_time(uint32_t ms);
void gles_set_window_size(int w, int h);
void gles_apply_viewport();
void gles_get_viewport(int& x, int& y, int& w, int& h);
bool gles_consume_frame_swapped();
void audio_init();
void audio_shutdown();
void audio_update(ArmCPU& cpu);
void audio_set_music_volume(int vol);
void audio_set_master_volume(int vol);
int  audio_get_music_volume();
int  audio_get_master_volume();

static bool g_running = true;
static int g_win_w = 960;
static int g_win_h = 720;
static bool g_has_focus = true;
static bool g_fullscreen = false;
static RECT g_prev_win_rc = {0};

static void toggle_fullscreen(HWND hwnd) {
    DWORD style = GetWindowLongA(hwnd, GWL_STYLE);
    if (!g_fullscreen) {
        GetWindowRect(hwnd, &g_prev_win_rc);
        MONITORINFO mi = { sizeof(mi) };
        if (GetMonitorInfoA(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            SetWindowLongA(hwnd, GWL_STYLE, (style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
            SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
            g_fullscreen = true;
        }
    } else {
        SetWindowLongA(hwnd, GWL_STYLE, (style & ~WS_POPUP) | WS_OVERLAPPEDWINDOW);
        SetWindowPos(hwnd, nullptr, g_prev_win_rc.left, g_prev_win_rc.top,
                     g_prev_win_rc.right - g_prev_win_rc.left,
                     g_prev_win_rc.bottom - g_prev_win_rc.top,
                     SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        g_fullscreen = false;
    }
}

#include "../live.hpp"
void refreshTextures();
static constexpr auto titleText="Sonic the Hedgehog (LeapFrog Didj) | Arrows/WASD: Move | Z: Jump | X: Spin";
static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CLOSE:
            g_running = false;
            return 0;
        case WM_DESTROY:
            g_running = false;
            PostQuitMessage(0);
            return 0;
        case WM_SYSKEYDOWN: if(wParam!=VK_F10)return DefWindowProcA(hwnd,msg,wParam,lParam);
        case WM_KEYDOWN:
            if(wParam==VK_F10){
                if(!(lParam & (1L<<30))){
                    screenConfig.toggle();
                    gles_set_window_size(g_win_w,g_win_h);
                    showMode(hwnd,titleText);
                }
                return 0;
            }
            if(wParam==VK_F12){
                if(!(lParam & (1L<<30))){
                    nextScale();
                    refreshTextures();
                    showMode(hwnd,titleText,true);
                }
                return 0;
            }
            if (wParam == VK_F11) {
                toggle_fullscreen(hwnd);
                return 0;
            }
            if (wParam == VK_F2 || wParam == VK_OEM_4) { // F2 or [ -> Music Down
                audio_set_music_volume(audio_get_music_volume() - 10);
                return 0;
            }
            if (wParam == VK_F3 || wParam == VK_OEM_6) { // F3 or ] -> Music Up
                audio_set_music_volume(audio_get_music_volume() + 10);
                return 0;
            }
            if (wParam == VK_F4 || wParam == VK_OEM_MINUS) { // F4 or - -> Master Down
                audio_set_master_volume(audio_get_master_volume() - 10);
                return 0;
            }
            if (wParam == VK_F5 || wParam == VK_OEM_PLUS) { // F5 or + -> Master Up
                audio_set_master_volume(audio_get_master_volume() + 10);
                return 0;
            }
            break;
        case WM_SIZE: {
            int w = LOWORD(lParam);
            int h = HIWORD(lParam);
            if (w > 0 && h > 0) {
                g_win_w = w;
                g_win_h = h;
                gles_set_window_size(w, h);
            }
            return 0;
        }
        case WM_ACTIVATE:
            g_has_focus = (LOWORD(wParam) != WA_INACTIVE);
            return 0;
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

static void save_bmp_screenshot(const char* filename) {
    int vx, vy, w, h;
    gles_get_viewport(vx, vy, w, h);
    if (w <= 0 || h <= 0) { w = g_win_w; h = g_win_h; vx = 0; vy = 0; }

    std::vector<uint8_t> pixels(w * h * 3);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadBuffer(GL_BACK);
    glReadPixels(vx, vy, w, h, GL_BGR_EXT, GL_UNSIGNED_BYTE, pixels.data());

    FILE* f = std::fopen(filename, "wb");
    if (!f) return;

    uint32_t row_stride = (w * 3 + 3) & ~3u;
    uint32_t img_size = row_stride * h;
    uint32_t file_size = 54 + img_size;

    uint8_t header[54];
    std::memset(header, 0, sizeof(header));
    header[0] = 'B';
    header[1] = 'M';
    std::memcpy(header + 2, &file_size, 4);
    uint32_t data_off = 54;
    std::memcpy(header + 10, &data_off, 4);
    uint32_t dib_size = 40;
    std::memcpy(header + 14, &dib_size, 4);
    int32_t bw = w, bh = h;
    std::memcpy(header + 18, &bw, 4);
    std::memcpy(header + 22, &bh, 4);
    uint16_t planes = 1, bpp = 24;
    std::memcpy(header + 26, &planes, 2);
    std::memcpy(header + 28, &bpp, 2);
    std::memcpy(header + 34, &img_size, 4);

    std::fwrite(header, 1, 54, f);
    std::vector<uint8_t> row(row_stride, 0);
    for (int y = 0; y < h; ++y) {
        std::memcpy(row.data(), &pixels[y * w * 3], w * 3);
        std::fwrite(row.data(), 1, row_stride, f);
    }
    std::fclose(f);
    std::printf("[VERIFY] Saved screenshot: %s (%dx%d)\n", filename, w, h);
    std::fflush(stdout);
}

static void update_host_input(ArmCPU& cpu, bool verify_mode, bool verify_micromods, int frame) {
    // TInput live button array at 0x0017e700 (12 uint32_t entries, 0x00010000 = pressed, 0 = released)
    // 0: Up, 1: Down, 2: Right, 3: Left, 4: A, 5: B, 6: L, 7: R, 8: Menu, 9: Pause, 10: Hint, 11: Brightness
    bool btn[12] = {false};

    if (g_has_focus || verify_mode) {
        auto key = [](int vk) -> bool {
            return (GetAsyncKeyState(vk) & 0x8000) != 0;
        };
        if (!verify_mode) {
            btn[0]  = key(VK_UP)    || key('W');
            btn[1]  = key(VK_DOWN)  || key('S');
            btn[2]  = key(VK_RIGHT) || key('D');
            btn[3]  = key(VK_LEFT)  || key('A');
            btn[4]  = key('Z')      || key(VK_SPACE) || key(VK_RETURN);
            btn[5]  = key('X')      || key(VK_BACK)  || key(VK_SHIFT);
            btn[6]  = key('Q')      || key('C');
            btn[7]  = key('E')      || key('V');
            btn[8]  = key('M')      || key(VK_ESCAPE);
            btn[9]  = key('P');
            btn[10] = key('H')      || key(VK_TAB);
            btn[11] = key(VK_F1);
        }
    }

    if (verify_mode) {
        if (verify_micromods) {
            // Frame 260: Press A on title screen to go to Main Menu
            if (frame >= 260 && frame <= 264) btn[4] = true;
            // Frame 310: Down (Zone Selection)
            if (frame >= 310 && frame <= 314) btn[1] = true;
            // Frame 325: Down (MicroMods)
            if (frame >= 325 && frame <= 329) btn[1] = true;
            // Frame 345: Press A to enter MicroMods menu
            if (frame >= 345 && frame <= 349) btn[4] = true;
            // Frame 420: Right (switch screen)
            if (frame >= 420 && frame <= 424) btn[2] = true;
            // Frame 490: Right (switch screen)
            if (frame >= 490 && frame <= 494) btn[2] = true;
            // Frame 550: Right (switch screen)
            if (frame >= 550 && frame <= 554) btn[2] = true;
        } else {
            // Simulate pressing A to advance past Title Screen and Menu into Green Hill Zone 1
            if ((frame >= 260 && frame <= 264) ||
                (frame >= 310 && frame <= 314)) {
                btn[4] = true; // Button A
            }
            if (frame >= 420 && frame <= 580) {
                btn[2] = true; // Hold Right in Green Hill Zone 1
            }
            if (frame >= 500 && frame <= 510) {
                btn[4] = true; // Jump in Green Hill Zone 1
            }
        }
    }

    const uint32_t kInputBase = 0x0017e700u;
    for (int i = 0; i < 12; ++i) {
        cpu.write32(kInputBase + i * 4u, btn[i] ? 0x00010000u : 0x00000000u);
    }
}

int main(int argc, char** argv) {
    bool verify_mode = false; bool pauseTest=false;
    bool verify_micromods = false;
    for (int i = 1; i < argc; ++i) {
        if(!std::strcmp(argv[i],"--verify-pause")){pauseTest=true;verify_mode=true;}
        if (std::strcmp(argv[i], "--verify") == 0) {
            verify_mode = true;
        } else if (std::strcmp(argv[i], "--verify-micromods") == 0) {
            verify_mode = true;
            verify_micromods = true;
        }
    }

    // Set working directory to executable directory so relative asset paths resolve cleanly
    char exe_path[MAX_PATH] = {0};
    if (GetModuleFileNameA(nullptr, exe_path, MAX_PATH) > 0) {
        char* last_slash = std::strrchr(exe_path, '\\');
        if (!last_slash) last_slash = std::strrchr(exe_path, '/');
        if (last_slash) {
            *last_slash = '\0';
            SetCurrentDirectoryA(exe_path);
            hle_set_game_root(exe_path);
        }
    }
    CreateDirectoryA("Saves", nullptr);

    // Create Win32 OpenGL window BEFORE loading App.so / running init arrays
    HINSTANCE hInst = GetModuleHandleA(nullptr);
    WNDCLASSEXA wc;
    std::memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_OWNDC | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hIcon = LoadIconA(hInst, MAKEINTRESOURCEA(1));
    wc.hIconSm = LoadIconA(hInst, MAKEINTRESOURCEA(1));
    wc.hCursor = LoadCursorA(nullptr, IDC_ARROW);
    wc.lpszClassName = "SonicDidjPortWndClass";
    RegisterClassExA(&wc);

    if(screenConfig.fill)g_win_h=540;
    RECT rc = {0, 0, g_win_w, g_win_h};
    DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    AdjustWindowRect(&rc, style, FALSE);

    HWND hwnd = CreateWindowExA(
        0,
        wc.lpszClassName,
        "Sonic the Hedgehog (LeapFrog Didj PC Port)",
        style,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, hInst, nullptr
    );

    // Ensure the client area is exact 960x720 (integer 3x scale)
    RECT client_rc;
    GetClientRect(hwnd, &client_rc);
    int cw = client_rc.right - client_rc.left;
    int ch = client_rc.bottom - client_rc.top;
    if (cw != g_win_w || ch != g_win_h) {
        RECT win_rc;
        GetWindowRect(hwnd, &win_rc);
        int ww = (win_rc.right - win_rc.left) + (g_win_w - cw);
        int wh = (win_rc.bottom - win_rc.top) + (g_win_h - ch);
        SetWindowPos(hwnd, nullptr, 0, 0, ww, wh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }

    HDC hdc = GetDC(hwnd);
    PIXELFORMATDESCRIPTOR pfd;
    std::memset(&pfd, 0, sizeof(pfd));
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cAlphaBits = 8;
    pfd.cDepthBits = 24;
    pfd.cStencilBits = 8;
    pfd.iLayerType = PFD_MAIN_PLANE;

    int pf = ChoosePixelFormat(hdc, &pfd);
    SetPixelFormat(hdc, pf, &pfd);
    HGLRC hglrc = wglCreateContext(hdc);
    wglMakeCurrent(hdc, hglrc);
    showMode(hwnd,titleText);

    gles_set_window_size(g_win_w, g_win_h);
    audio_init();

    // Initialize ARM CPU and load App.so (which also runs .init_array constructors)
    ArmCPU cpu;
    std::memset(&cpu, 0, sizeof(cpu));

    if (!elf_load_app_so(cpu, "App.so")) {
        MessageBoxA(hwnd, "Failed to load App.so! Make sure App.so is in the game directory.", "Sonic the Hedgehog - Error", MB_ICONERROR | MB_OK);
        return 1;
    }

    // Allocate and construct TApplication instance (matching main() at 0x000f5ec4)
    uint32_t app_ptr = guest_malloc(cpu, 0x20u);
    arm_call_func(cpu, 0x0013cb24u, app_ptr, 0u); // TApplication::TApplication(app, NULL)
    std::printf("[MAIN] TApplication constructed at 0x%08x, calling Enter()...\n", app_ptr);
    std::fflush(stdout);

    // Call TApplication::Enter(app) (0x0013c9b0)
    arm_call_func(cpu, 0x0013c9b0u, app_ptr);
    std::printf("[MAIN] TApplication::Enter() completed! Starting frame loop...\n");
    std::fflush(stdout);

    int frame = 0;
    timeBeginPeriod(1);
    LARGE_INTEGER perf_freq, last_counter;
    QueryPerformanceFrequency(&perf_freq);
    QueryPerformanceCounter(&last_counter);

    while (g_running) {
        MSG msg;
        while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                g_running = false;
            }
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (!g_running) break;

        if (cpu.halted) {
            std::printf("[MAIN] CPU halted / exit requested (Didj Home). Exiting cleanly...\n");
            break;
        }

        if (verify_mode) {
            hle_advance_virtual_time(33);
        }

        update_host_input(cpu, verify_mode, verify_micromods, frame);
        if(pauseTest && frame>=478 && frame<483)cpu.write32(0x0017e700u+9*4,65536);
        audio_update(cpu);

        (void)gles_consume_frame_swapped();
        gles_apply_viewport();
        arm_call_func(cpu, 0x0013ca40u, app_ptr); // TApplication::Update(app)

        if (verify_mode && (frame == 435 || frame == 495 || frame == 40 || frame == 140 || frame == 250 || frame == 380 || frame == 460 || frame == 530 || frame == 580)) {
            char snap_name[64];
            std::snprintf(snap_name, sizeof(snap_name), "frame_%04d.bmp", frame);
            save_bmp_screenshot(snap_name);
        }

        bool present=gles_consume_frame_swapped() && (verify_mode || shouldPresent(frame,30));
        bool shown=present && SwapBuffers(hdc);
        recordFrame(hwnd,titleText,shown);

        ++frame;
        if (verify_mode && frame >= 600) {
            std::printf("[VERIFY] Reached %d frames, exiting cleanly...\n", frame);
            std::fflush(stdout);
            break;
        }

        if (!verify_mode) {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            double elapsed_ms = (static_cast<double>(now.QuadPart - last_counter.QuadPart) * 1000.0) / static_cast<double>(perf_freq.QuadPart);
            // 33.333 ms = exact 30.0 FPS authentic handheld console rate
            const double kTargetFrameMs = 33.333333;
            if (elapsed_ms < kTargetFrameMs) {
                DWORD sleep_ms = static_cast<DWORD>(kTargetFrameMs - elapsed_ms);
                if (sleep_ms > 1) {
                    Sleep(sleep_ms - 1);
                }
                while (true) {
                    QueryPerformanceCounter(&now);
                    elapsed_ms = (static_cast<double>(now.QuadPart - last_counter.QuadPart) * 1000.0) / static_cast<double>(perf_freq.QuadPart);
                    if (elapsed_ms >= kTargetFrameMs) break;
                }
            }
            last_counter = now;
        }
    }

    timeEndPeriod(1);

    // Call TApplication::Exit(app) (0x0013cba4) so profile and save files flush cleanly
    std::printf("[MAIN] Calling TApplication::Exit()...\n");
    std::fflush(stdout);
    arm_call_func(cpu, 0x0013cba4u, app_ptr);

    audio_shutdown();
    wglMakeCurrent(nullptr, nullptr);
    wglDeleteContext(hglrc);
    ReleaseDC(hwnd, hdc);
    DestroyWindow(hwnd);
    return 0;
}
