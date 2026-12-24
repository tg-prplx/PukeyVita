#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <xinput.h>
#include "core/data_view.hpp"
#include "core/game.hpp"
#include <memory>
#include <algorithm>
#include <cstdint>
#include <random>
#include <string>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace {
using namespace pv;
std::uint32_t pixels[width * height];
using Act = game::Game::Action;
// Input collected by the window procedure between two frames.
std::vector<int> keysDown;                  // virtual keys pressed, without auto-repeat
bool mouseMoved=false, mousePressed=false, mouseBack=false;
int mouseX=0, mouseY=0;                     // client area
int wheelTurn=0;                            // WHEEL_DELTA units not used yet
constexpr int gameHeight = 540;             // the picture of the game inside the canvas

// The picture keeps 16:9 inside the client area.
RECT pictureArea(HWND window) {
    RECT c{};
    GetClientRect(window, &c);
    const int cw = std::max(1L, c.right), ch = std::max(1L, c.bottom);
    int w = cw, h = cw * gameHeight / int(width);
    if (h > ch) { h = ch; w = ch * int(width) / gameHeight; }
    return {(cw - w) / 2, (ch - h) / 2, (cw - w) / 2 + w, (ch - h) / 2 + h};
}
void toggleFullscreen(HWND window) {
    static WINDOWPLACEMENT before{sizeof(WINDOWPLACEMENT)};
    const DWORD style = DWORD(GetWindowLongPtrW(window, GWL_STYLE));
    MONITORINFO monitor{sizeof(MONITORINFO)};
    if (style & WS_OVERLAPPEDWINDOW) {
        if (!GetWindowPlacement(window, &before) ||
            !GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) return;
        const RECT& r = monitor.rcMonitor;
        SetWindowLongPtrW(window, GWL_STYLE, LONG_PTR(style & ~DWORD(WS_OVERLAPPEDWINDOW)));
        SetWindowPos(window, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    } else {
        SetWindowLongPtrW(window, GWL_STYLE, LONG_PTR(style | WS_OVERLAPPEDWINDOW));
        SetWindowPlacement(window, &before);
        SetWindowPos(window, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
}
LRESULT CALLBACK events(HWND window, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_DESTROY: PostQuitMessage(0); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_SYSKEYDOWN:
        if (w == VK_RETURN && !(l & (1 << 30))) { toggleFullscreen(window); return 0; }
        break;
    case WM_KEYDOWN:
        if (l & (1 << 30)) return 0;
        if (w == VK_F11) toggleFullscreen(window);
        else keysDown.push_back(int(w));
        return 0;
    case WM_MOUSEMOVE: mouseX = GET_X_LPARAM(l); mouseY = GET_Y_LPARAM(l); mouseMoved = true; return 0;
    case WM_LBUTTONDOWN: mouseX = GET_X_LPARAM(l); mouseY = GET_Y_LPARAM(l); mousePressed = true; return 0;
    case WM_RBUTTONDOWN: mouseBack = true; return 0;
    case WM_MOUSEWHEEL: wheelTurn += GET_WHEEL_DELTA_WPARAM(w); return 0;
    }
    return DefWindowProcW(window, msg, w, l);
}
bool down(int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; }
// Links of the title menu open in the browser of the user; only web addresses.
void openLink(std::string url) {
    while (!url.empty() && url.back() == ' ') url.pop_back();
    if (url.rfind("https://", 0) == 0) ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// Keys of the original input contexts (IMC_Common, IMC_Menu, IMC_MainGame, IMC_Search); V, H and
// F stand in for the buttons it leaves to the mouse. While walking WASD and the arrows walk.
void key(game::Game& session, int k) {
    const bool walking = session.walking();
    switch (k) {
    case VK_UP: case 'W': if (!walking) session.action(Act::Up); return;
    case VK_DOWN: case 'S': if (!walking) session.action(Act::Down); return;
    case VK_LEFT: case 'A': if (!walking) session.action(Act::Left); return;
    case VK_RIGHT: case 'D': if (!walking) session.action(Act::Right); return;
    case VK_RETURN: case VK_SPACE: session.action(Act::Confirm); return;
    case 'E': session.action(walking ? Act::Confirm : Act::NextTab); return;
    case 'Q': session.action(Act::PrevTab); return;
    case VK_TAB: case VK_BACK: session.action(Act::Back); return;
    case VK_ESCAPE: session.escape(); return;
    case 'O': session.action(Act::Pause); return;
    case 'F': session.action(Act::Skip); return;
    case 'H': session.action(Act::ViewHand); return;
    case 'V': session.action(Act::ViewStatus); return;
    }
}
// Xbox-compatible pad, the buttons as on the Vita.
struct Pad {
    using Read = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
    Read read = nullptr;
    WORD last = 0;
    double retry = 0;
    double lx = 0, ly = 0, rx = 0, ry = 0;
    Pad() {
        if (HMODULE lib = LoadLibraryW(L"xinput1_4.dll"))
            read = reinterpret_cast<Read>(reinterpret_cast<void*>(GetProcAddress(lib, "XInputGetState")));
    }
    void poll(game::Game& session, double dt) {
        lx = ly = rx = ry = 0;
        if (!read) return;
        if (retry > 0) { retry -= dt; return; }
        XINPUT_STATE s{};
        if (read(0, &s) != ERROR_SUCCESS) { retry = 2; last = 0; return; }     // asking for an absent pad is slow
        const WORD pressed = WORD(s.Gamepad.wButtons & ~last);
        last = s.Gamepad.wButtons;
        const std::pair<WORD, Act> map[] = {
            {WORD(XINPUT_GAMEPAD_DPAD_UP), Act::Up}, {WORD(XINPUT_GAMEPAD_DPAD_DOWN), Act::Down},
            {WORD(XINPUT_GAMEPAD_DPAD_LEFT), Act::Left}, {WORD(XINPUT_GAMEPAD_DPAD_RIGHT), Act::Right},
            {WORD(XINPUT_GAMEPAD_A), Act::Confirm}, {WORD(XINPUT_GAMEPAD_B), Act::Back},
            {WORD(XINPUT_GAMEPAD_Y), Act::ViewHand}, {WORD(XINPUT_GAMEPAD_X), Act::ViewStatus},
            {WORD(XINPUT_GAMEPAD_LEFT_SHOULDER), Act::PrevTab}, {WORD(XINPUT_GAMEPAD_RIGHT_SHOULDER), Act::NextTab},
            {WORD(XINPUT_GAMEPAD_START), Act::Pause}, {WORD(XINPUT_GAMEPAD_BACK), Act::Skip}};
        for (const auto& [button, act] : map) if (pressed & button) session.action(act);
        auto stick = [](SHORT x, SHORT y, double& ox, double& oy) {
            const double fx = x / 32767.0, fy = y / 32767.0, m = std::hypot(fx, fy);
            if (m < 0.24) return;
            const double k = std::min(1.0, (m - 0.24) / 0.76) / m;
            ox = fx * k; oy = fy * k;
        };
        stick(s.Gamepad.sThumbLX, s.Gamepad.sThumbLY, lx, ly);
        stick(s.Gamepad.sThumbRX, s.Gamepad.sThumbRY, rx, ry);
    }
};
}

int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR line, int show) {
    std::string args(line);                                     // the shell adds a space at the end
    while (!args.empty() && args.back() == ' ') args.pop_back();
    const bool playSmoke = args == "--play-smoke";
    const bool smoke = args == "--smoke";
    if (smoke || playSmoke) _putenv_s("PV_AUDIO_OFF", "1");      // checks run silent
    SetProcessDPIAware();
    char location[1024]{};
    const DWORD n=GetModuleFileNameA(nullptr,location,sizeof(location));
    if (!n || n>=sizeof(location)) return 1;
    std::string root(location);
    root.resize(root.find_last_of("\\/")+1);
    root+="Paks";
    if (GetFileAttributesA(root.c_str())==INVALID_FILE_ATTRIBUTES)
        root=R"(C:\Program Files (x86)\Steam\steamapps\common\PUKEY_GODDESS_SHOT_TRICK\PUKEY_GODDESS_SHOT_TRICK\Content\Paks)";
    if (!args.empty() && !smoke && !playSmoke) {
        root=args;
        if (root.size()>1 && root.front()=='"' && root.back()=='"') root=root.substr(1,root.size()-2);
    }
    WNDCLASSW cls{};
    cls.hInstance = instance;
    cls.lpszClassName = L"PVProbe";
    cls.lpfnWndProc = events;
    cls.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    cls.hIcon = LoadIconW(cls.hInstance, MAKEINTRESOURCEW(1));      // packaging/windows.rc
    if (!RegisterClassW(&cls)) return 1;
    const DWORD style = WS_OVERLAPPEDWINDOW;
    // The largest whole step of 960x540 that leaves room on the screen.
    const int steps = std::max(2, std::min(GetSystemMetrics(SM_CXSCREEN) * 9 / 10 * 2 / int(width), GetSystemMetrics(SM_CYSCREEN) * 8 / 10 * 2 / gameHeight));
    RECT bounds{0,0,LONG(width) * steps / 2,gameHeight * steps / 2};
    AdjustWindowRect(&bounds, style, FALSE);
    HWND window = CreateWindowW(cls.lpszClassName,
        L"PukeyVita",
        style, CW_USEDEFAULT, CW_USEDEFAULT, bounds.right-bounds.left, bounds.bottom-bounds.top,
        nullptr, nullptr, instance, nullptr);
    if (!window) return 2;
    if (!smoke && !playSmoke) ShowWindow(window, show);
    BITMAPINFO info{};
    auto& h = info.bmiHeader;
    h.biSize = sizeof(h);
    h.biWidth = width;
    h.biHeight = -height;
    h.biPlanes = 1;
    h.biBitCount = 32;
    // Schema of the owner's EXE (tools/reflect.py): next to the program or in build/.
    std::string schema(location);
    schema.resize(schema.find_last_of("\\/")+1);
    schema+= GetFileAttributesA((schema+"schema.txt").c_str())!=INVALID_FILE_ATTRIBUTES ? "schema.txt" : "..\\schema.txt";
    // Converted sounds (tools/vita_audio.py): "audio" next to the program or build/vita_audio.
    if (!std::getenv("PV_AUDIO_DIR")) for (const char* place:{"audio","..\\vita_audio"}) {
        std::string sounds(location);
        sounds.resize(sounds.find_last_of("\\/")+1);
        sounds+=place;
        if (GetFileAttributesA((sounds+"\\manifest.tsv").c_str())==INVALID_FILE_ATTRIBUTES) continue;
        _putenv_s("PV_AUDIO_DIR",sounds.c_str());
        break;
    }
    static io::Mount mount;
    mount.begin(smoke ? nullptr : root.c_str(),schema.c_str());
    // Save data next to the program unless PV_SAVE names a file.
    std::string save;
    if (!smoke && !playSmoke) {
        if (const char* env=std::getenv("PV_SAVE")) save=env;
        else {
            save=location;
            save.resize(save.find_last_of("\\/")+1);
            save+="save.bin";
            _putenv_s("PV_SAVE",save.c_str());         // the settings are kept beside it
        }
    }
    bool busy=true, started=false, looking=false;
    std::unique_ptr<game::Game> session;
    Pad pad;
    auto lastTick=std::chrono::steady_clock::now();
    using namespace std::chrono;
    for (unsigned frame=0; ; ++frame) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return smoke ? 3 : 0;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        const auto now=steady_clock::now();
        double dt=std::clamp(duration<double>(now-lastTick).count(),0.0,0.1);
        lastTick=now;
        const bool active=!smoke && !playSmoke && GetForegroundWindow()==window;
        // While walking the mouse turns the view: hidden and kept in the middle of the window.
        const bool look=active && session && session->walking();
        double lx=0, ly=0, rx=0, ry=0;
        if (look!=looking) {
            looking=look;
            ShowCursor(!look);
        }
        if (look) {
            RECT c{};
            GetClientRect(window,&c);
            POINT middle{c.right/2,c.bottom/2}, at{};
            ClientToScreen(window,&middle);
            GetCursorPos(&at);
            if (mouseMoved && dt>0) {
                // The stick gives a speed; 0.0035 of full speed per pixel and second.
                rx=std::clamp((at.x-middle.x)*0.0035/dt,-1.0,1.0);
                ry=std::clamp((middle.y-at.y)*0.0035/dt,-1.0,1.0);
            }
            SetCursorPos(middle.x,middle.y);
            const double x=double(down('D') || down(VK_RIGHT))-double(down('A') || down(VK_LEFT));
            const double y=double(down('W') || down(VK_UP))-double(down('S') || down(VK_DOWN));
            const double m=std::max(1.0,std::hypot(x,y));
            lx=x/m; ly=y/m;
        }
        if (active && session) {
            pad.poll(*session,dt);
            if (pad.lx || pad.ly) { lx=pad.lx; ly=pad.ly; }
            if (pad.rx || pad.ry) { rx=pad.rx; ry=pad.ry; }
            for (int k:keysDown) key(*session,k);
            const Act directions[]={Act::Up,Act::Down,Act::Left,Act::Right};
            const int keys[][2]={{VK_UP,'W'},{VK_DOWN,'S'},{VK_LEFT,'A'},{VK_RIGHT,'D'}};
            const WORD cross[]={XINPUT_GAMEPAD_DPAD_UP,XINPUT_GAMEPAD_DPAD_DOWN,XINPUT_GAMEPAD_DPAD_LEFT,XINPUT_GAMEPAD_DPAD_RIGHT};
            const Act* held=nullptr;
            for (int i=0;i<4 && !look;++i)
                if (down(keys[i][0]) || down(keys[i][1]) || (pad.last & cross[i])) held=&directions[i];
            session->hold(held,dt);
            if (const int turns=wheelTurn/WHEEL_DELTA) { session->wheel(turns); wheelTurn-=turns*WHEEL_DELTA; }
            if (mouseBack) session->action(Act::Back);
            if (look) { if (mousePressed) session->action(Act::Confirm); }
            else if (mouseMoved || mousePressed) {
                const RECT r=pictureArea(window);
                const double x=double(mouseX-r.left)*int(width)/std::max(1L,r.right-r.left);
                const double y=double(mouseY-r.top)*gameHeight/std::max(1L,r.bottom-r.top);
                if (x>=0 && y>=0 && x<int(width) && y<gameHeight) session->pointer(x,y,mousePressed);
            }
        } else if (active) for (int k:keysDown) {
            if (k==VK_ESCAPE) { DestroyWindow(window); return 0; }
            if (k==VK_RETURN && !busy) {
                mount.begin(root.c_str(),schema.c_str());
                started=false; busy=true;
            }
        }
        if (session) session->stick(lx,ly,rx,ry);
        keysDown.clear();
        mouseMoved=mousePressed=mouseBack=false;
        if (session && session->quit) break;
        if (busy) {
            const auto deadline=steady_clock::now()+milliseconds(13);
            do { busy=mount.step(); } while (busy && steady_clock::now()<deadline);
        }
        if (!busy && !started && mount.report().phase==io::Phase::mounted && mount.objects()) {
            started=true;
            session=std::make_unique<game::Game>(mount,"en",save);
            if (!playSmoke) {
                std::random_device device;
                session->reseed((std::uint64_t(device())<<32)^device()^
                                std::uint64_t(std::chrono::system_clock::now().time_since_epoch().count()));
            }
            session->machine.natives["KismetSystemLibrary.LaunchURL"]=[](pv::vm::Call& call) {
                if (!call.args.empty() && call.args[0]) openLink(call.args[0]->s);
            };
            if (!session->start()) { session.reset(); return 9; }
            dt=0;
        }
        if (playSmoke && !busy) {
            if (!session) return 10;
            while (session->time<60) session->update(1.0/30);
            bool title=false;
            for (const auto& widget:session->screen.viewport) title|=widget.second->cls=="WB_Title_C";
            if (!title) return 11;
        }
        if (session) {
            session->update(dt);
            auto* rgba=reinterpret_cast<io::Byte*>(pixels+width*2);
            session->render(rgba,width,540,0.5f);
            // Game renders RGBA, Windows BI_RGB expects BGRA.
            for (unsigned i=0;i<width*540;++i) std::swap(rgba[i*4],rgba[i*4+2]);
        } else io::display(mount.report(),pixels,Layout::argb);
        HDC dc = GetDC(window);
        if (!dc) return 5;
        // The game picture lies between two empty lines of the canvas (as on the Vita screen).
        const RECT r=pictureArea(window);
        RECT c{};
        GetClientRect(window,&c);
        const HBRUSH black=HBRUSH(GetStockObject(BLACK_BRUSH));
        const RECT bars[]={{0,0,c.right,r.top},{0,r.bottom,c.right,c.bottom},{0,r.top,r.left,r.bottom},{r.right,r.top,c.right,r.bottom}};
        for (const RECT& bar:bars) if (bar.right>bar.left && bar.bottom>bar.top) FillRect(dc,&bar,black);
        const bool whole=(r.right-r.left)%int(width)==0;
        SetStretchBltMode(dc,whole ? COLORONCOLOR : HALFTONE);
        SetBrushOrgEx(dc,0,0,nullptr);
        BITMAPINFO picture=info;
        picture.bmiHeader.biHeight=session ? -gameHeight : -int(height);
        const int rows = StretchDIBits(dc,r.left,r.top,r.right-r.left,r.bottom-r.top,
                                       0,0,width,session ? gameHeight : int(height),
                                       session ? pixels+width*2 : pixels,&picture,DIB_RGB_COLORS,SRCCOPY);
        ReleaseDC(window,dc);
        if (rows <= 0) return 6;
        if ((smoke && frame==3) || (playSmoke && session)) break;
        if (!busy) std::this_thread::sleep_for(milliseconds(session ? 16 : 32));
    }
    DestroyWindow(window);
    return 0;
}
