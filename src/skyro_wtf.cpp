#ifndef UNICODE
#define UNICODE
#endif

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dwmapi.h>
#include <d3d11.h>
#include <dxgi.h>
#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"
#include "backends/imgui_impl_win32.h"
#include "backends/imgui_impl_dx11.h"
#include "tp_guard_lua.h"
#include "job_feed.h"

#ifdef _MSC_VER
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dwmapi.lib")
#endif

#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

namespace {

constexpr int kWindowWidth = 640;
constexpr int kWindowHeight = 600;
constexpr int kTopBarHeight = 56;
constexpr float kDefaultDelaySeconds = 0.15f;
constexpr int kDefaultRetryCount = 10;
constexpr float kMinDelaySeconds = 0.01f;
constexpr float kMaxDelaySeconds = 60.0f;
constexpr int kMinRetryCount = 1;
constexpr int kMaxRetryCount = 1000;
constexpr float kScrollStep = 52.0f;
constexpr float kScrollSmoothing = 13.0f;
constexpr float kPi = 3.14159265358979323846f;

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
IDXGISwapChain* g_swapChain = nullptr;
ID3D11RenderTargetView* g_renderTarget = nullptr;
ID3D11ShaderResourceView* g_background = nullptr;
ULONG_PTR g_gdiplusToken = 0;
HWND g_window = nullptr;
UINT g_resizeWidth = 0;
UINT g_resizeHeight = 0;
int g_windowWidth = kWindowWidth;
int g_windowHeight = kWindowHeight;
int g_backgroundWidth = 1;
int g_backgroundHeight = 1;

ImFont* g_font = nullptr;
ImFont* g_fontBold = nullptr;
ImFont* g_fontSmall = nullptr;

float g_delaySeconds = kDefaultDelaySeconds;
int g_retryCount = kDefaultRetryCount;
float g_rejoinPulse = 0.0f;
bool g_topMost = false;
bool g_serverOn = true;
float g_serverPulse = 1.0f;
float g_pendingWheel = 0.0f;
float g_scrollTarget = 0.0f;
float g_scrollCurrent = 0.0f;
float g_scrollMax = 0.0f;
std::string g_scriptMessage;
float g_scriptPulse = 0.0f;
float g_autoStopTimer = 0.0f;
float g_contentHeight = 600.0f;     // measured from the last frame
bool g_autoJoin = true;
job_feed::JobFeed g_feed;
float g_uiTime = 0.0f;                  // seconds since the window opened; drives animations
float g_loadAlpha = 1.0f;               // loading screen opacity, eased to 0 once the feed is ready
bool g_loadDone = false;
ImVec4 g_pillColor = ImVec4(1.00f, 0.82f, 0.40f, 1.0f);   // eased toward the connection state color
constexpr float kMinLoadingSeconds = 1.0f;

std::string WideToUtf8(const std::wstring& value) {
    int needed = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return "";
    std::string result(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), &result[0], needed, nullptr, nullptr);
    return result;
}

std::wstring ModuleDirectory() {
    wchar_t path[MAX_PATH] = {};
    DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return L"";
    std::wstring full(path, length);
    size_t slash = full.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return L"";
    return full.substr(0, slash + 1);
}

std::string ReplaceAll(std::string value, const std::string& from, const std::string& to) {
    if (from.empty()) return value;
    size_t position = 0;
    while ((position = value.find(from, position)) != std::string::npos) {
        value.replace(position, from.size(), to);
        position += to.size();
    }
    return value;
}

std::string BuildLuaScript() {
    char delay[32];
    char retry[32];
    std::snprintf(delay, sizeof(delay), "%.2f", g_delaySeconds);
    std::snprintf(retry, sizeof(retry), "%d", g_retryCount);

    std::string script = tp_guard::kLuaScript;
    script = ReplaceAll(std::move(script), "__TP_GUARD_DELAY__", delay);
    script = ReplaceAll(std::move(script), "__TP_GUARD_RETRY__", retry);
    return script;
}

bool WriteLuaScript() {
    std::wstring directory = ModuleDirectory();
    std::wstring scriptDirectory = directory.empty() ? L"lua" : directory + L"lua";
    CreateDirectoryW(scriptDirectory.c_str(), nullptr);

    std::wstring scriptPath = scriptDirectory + L"\\skyro_wtf.lua";
    HANDLE file = CreateFileW(scriptPath.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;

    std::string script = BuildLuaScript();
    DWORD written = 0;
    BOOL ok = WriteFile(file, script.data(), static_cast<DWORD>(script.size()), &written, nullptr);
    CloseHandle(file);
    return ok != FALSE && written == static_cast<DWORD>(script.size());
}

ImVec4 AccentColor() {
    return ImVec4(0.69f, 0.31f, 1.00f, 1.0f);
}

ImU32 AccentU32(float alpha) {
    ImVec4 accent = AccentColor();
    return ImGui::ColorConvertFloat4ToU32(ImVec4(accent.x, accent.y, accent.z, alpha));
}

void ApplyTheme() {
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    ImVec4 accent = AccentColor();

    style.WindowBorderSize = 0.0f;
    style.FrameBorderSize = 0.0f;
    style.PopupBorderSize = 0.0f;
    style.ChildBorderSize = 1.0f;
    style.WindowRounding = 14.0f;
    style.ChildRounding = 14.0f;
    style.FrameRounding = 8.0f;
    style.GrabRounding = 7.0f;
    style.ScrollbarRounding = 7.0f;
    style.WindowPadding = ImVec2(14.0f, 8.0f);
    style.FramePadding = ImVec2(9.0f, 7.0f);
    style.ItemSpacing = ImVec2(10.0f, 8.0f);
    style.ItemInnerSpacing = ImVec2(7.0f, 4.0f);
    style.Alpha = 1.0f;

    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    style.Colors[ImGuiCol_ChildBg] = ImVec4(0.035f, 0.018f, 0.070f, 0.32f);
    style.Colors[ImGuiCol_FrameBg] = ImVec4(0.12f, 0.07f, 0.19f, 0.62f);
    style.Colors[ImGuiCol_FrameBgHovered] = ImVec4(accent.x * 0.42f, accent.y * 0.42f, accent.z * 0.42f, 0.70f);
    style.Colors[ImGuiCol_FrameBgActive] = ImVec4(accent.x * 0.55f, accent.y * 0.55f, accent.z * 0.55f, 0.78f);
    style.Colors[ImGuiCol_Button] = ImVec4(accent.x * 0.55f, accent.y * 0.55f, accent.z * 0.55f, 0.84f);
    style.Colors[ImGuiCol_ButtonHovered] = ImVec4(accent.x * 0.82f, accent.y * 0.82f, accent.z * 0.82f, 0.94f);
    style.Colors[ImGuiCol_ButtonActive] = ImVec4(accent.x, accent.y, accent.z, 1.0f);
    style.Colors[ImGuiCol_Border] = ImVec4(accent.x, accent.y, accent.z, 0.22f);
    style.Colors[ImGuiCol_Separator] = ImVec4(accent.x, accent.y, accent.z, 0.28f);
    style.Colors[ImGuiCol_CheckMark] = ImVec4(accent.x, accent.y, accent.z, 1.0f);
    style.Colors[ImGuiCol_SliderGrab] = ImVec4(accent.x, accent.y, accent.z, 0.92f);
    style.Colors[ImGuiCol_Text] = ImVec4(0.97f, 0.96f, 1.00f, 1.0f);
    style.Colors[ImGuiCol_TextDisabled] = ImVec4(0.66f, 0.60f, 0.76f, 1.0f);
    style.Colors[ImGuiCol_NavHighlight] = ImVec4(accent.x, accent.y, accent.z, 0.55f);
}

void LoadFonts() {
    wchar_t windowsDirectory[MAX_PATH] = {};
    GetWindowsDirectoryW(windowsDirectory, MAX_PATH);
    std::wstring base(windowsDirectory);
    base += L"\\Fonts\\";

    ImGuiIO& io = ImGui::GetIO();
    g_font = io.Fonts->AddFontFromFileTTF(WideToUtf8(base + L"segoeui.ttf").c_str(), 15.0f);
    g_fontBold = io.Fonts->AddFontFromFileTTF(WideToUtf8(base + L"seguisb.ttf").c_str(), 19.0f);
    g_fontSmall = io.Fonts->AddFontFromFileTTF(WideToUtf8(base + L"segoeui.ttf").c_str(), 12.0f);
    if (!g_font) g_font = io.Fonts->AddFontDefault();
    if (!g_fontBold) g_fontBold = g_font;
    if (!g_fontSmall) g_fontSmall = g_font;
    io.Fonts->Build();
}

void LoadBackgroundTexture() {
    if (!g_device) return;

    std::wstring directory = ModuleDirectory();
    std::wstring path = directory.empty() ? L"assets\\login.jpg" : directory + L"assets\\login.jpg";
    Gdiplus::Image source(path.c_str());
    if (source.GetLastStatus() != Gdiplus::Ok) {
        g_backgroundWidth = 1;
        g_backgroundHeight = 1;
        return;
    }

    int width = static_cast<int>(source.GetWidth());
    int height = static_cast<int>(source.GetHeight());
    if (width <= 0 || height <= 0) return;

    Gdiplus::Bitmap bitmap(width, height, PixelFormat32bppARGB);
    Gdiplus::Graphics graphics(&bitmap);
    graphics.DrawImage(&source, 0, 0, width, height);

    Gdiplus::BitmapData data = {};
    Gdiplus::Rect bounds(0, 0, width, height);
    if (bitmap.LockBits(&bounds, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &data) != Gdiplus::Ok) return;

    D3D11_TEXTURE2D_DESC textureDesc = {};
    textureDesc.Width = static_cast<UINT>(width);
    textureDesc.Height = static_cast<UINT>(height);
    textureDesc.MipLevels = 1;
    textureDesc.ArraySize = 1;
    textureDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    textureDesc.SampleDesc.Count = 1;
    textureDesc.Usage = D3D11_USAGE_DEFAULT;
    textureDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA upload = {};
    upload.pSysMem = data.Scan0;
    upload.SysMemPitch = static_cast<UINT>(data.Stride);

    ID3D11Texture2D* texture = nullptr;
    ID3D11ShaderResourceView* view = nullptr;
    if (SUCCEEDED(g_device->CreateTexture2D(&textureDesc, &upload, &texture))) {
        D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc = {};
        viewDesc.Format = textureDesc.Format;
        viewDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        viewDesc.Texture2D.MipLevels = 1;
        if (SUCCEEDED(g_device->CreateShaderResourceView(texture, &viewDesc, &view))) {
            if (g_background) g_background->Release();
            g_background = view;
            g_backgroundWidth = width;
            g_backgroundHeight = height;
        } else if (view) {
            view->Release();
        }
        texture->Release();
    }
    bitmap.UnlockBits(&data);
}

void CreateRenderTarget();

bool CreateDeviceD3D(HWND hwnd) {
    DXGI_SWAP_CHAIN_DESC desc = {};
    desc.BufferCount = 2;
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BufferDesc.RefreshRate.Numerator = 60;
    desc.BufferDesc.RefreshRate.Denominator = 1;
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.OutputWindow = hwnd;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    HRESULT result = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                                    levels, 2, D3D11_SDK_VERSION, &desc,
                                                    &g_swapChain, &g_device, &level, &g_context);
    if (result == DXGI_ERROR_UNSUPPORTED) {
        result = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
                                                levels, 2, D3D11_SDK_VERSION, &desc,
                                                &g_swapChain, &g_device, &level, &g_context);
    }
    if (FAILED(result)) return false;

    CreateRenderTarget();
    return true;
}

void CreateRenderTarget() {
    ID3D11Texture2D* backBuffer = nullptr;
    if (SUCCEEDED(g_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))) {
        g_device->CreateRenderTargetView(backBuffer, nullptr, &g_renderTarget);
        backBuffer->Release();
    }
}

void CleanupRenderTarget() {
    if (g_renderTarget) {
        g_renderTarget->Release();
        g_renderTarget = nullptr;
    }
}

void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_background) {
        g_background->Release();
        g_background = nullptr;
    }
    if (g_swapChain) {
        g_swapChain->Release();
        g_swapChain = nullptr;
    }
    if (g_context) {
        g_context->Release();
        g_context = nullptr;
    }
    if (g_device) {
        g_device->Release();
        g_device = nullptr;
    }
}

void UpdateWindowRegion() {
    if (!g_window) return;
    HRGN region = CreateRoundRectRgn(0, 0, g_windowWidth + 1, g_windowHeight + 1, 22, 22);
    if (region) SetWindowRgn(g_window, region, TRUE);
}

void ApplyTopMost() {
    if (!g_window) return;
    SetWindowPos(g_window, g_topMost ? HWND_TOPMOST : HWND_NOTOPMOST,
                 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

void ApplyWindowEffects() {
    SetWindowLongPtrW(g_window, GWL_EXSTYLE, GetWindowLongPtrW(g_window, GWL_EXSTYLE) | WS_EX_LAYERED);
    SetLayeredWindowAttributes(g_window, 0, 255, LWA_ALPHA);

    MARGINS margins = {-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(g_window, &margins);

    int cornerPreference = 2;
    DwmSetWindowAttribute(g_window, DWMWA_WINDOW_CORNER_PREFERENCE, &cornerPreference, sizeof(cornerPreference));
    UpdateWindowRegion();
}

void RenderBlur() {
    struct AccentPolicy {
        int na;
        int nf;
        int nc;
        int nA;
    };
    struct WindowCompositionAttributeData {
        int attribute;
        PVOID data;
        ULONG size;
    };

    HMODULE user32 = LoadLibraryW(L"user32.dll");
    if (!user32) return;
    using SetWindowCompositionAttributeFn = BOOL(WINAPI*)(HWND, WindowCompositionAttributeData*);
    FARPROC address = GetProcAddress(user32, "SetWindowCompositionAttribute");
    SetWindowCompositionAttributeFn setAttribute = nullptr;
    if (address) std::memcpy(&setAttribute, &address, sizeof(setAttribute));
    if (setAttribute) {
        AccentPolicy policy = {3, 0, 0, 0};
        WindowCompositionAttributeData data = {19, &policy, sizeof(policy)};
        setAttribute(g_window, &data);
    }
    FreeLibrary(user32);
}

void CalculateCoverUv(ImVec2 area, ImVec2& uv0, ImVec2& uv1) {
    if (area.x <= 0.0f || area.y <= 0.0f || g_backgroundWidth <= 0 || g_backgroundHeight <= 0) {
        uv0 = ImVec2(0.0f, 0.0f);
        uv1 = ImVec2(1.0f, 1.0f);
        return;
    }

    const float viewAspect = area.x / area.y;
    const float imageAspect = static_cast<float>(g_backgroundWidth) / static_cast<float>(g_backgroundHeight);
    uv0 = ImVec2(0.0f, 0.0f);
    uv1 = ImVec2(1.0f, 1.0f);

    if (imageAspect > viewAspect) {
        const float visible = viewAspect / imageAspect;
        uv0.x = 0.5f - visible * 0.5f;
        uv1.x = 0.5f + visible * 0.5f;
    } else {
        const float visible = imageAspect / viewAspect;
        uv0.y = 0.5f - visible * 0.5f;
        uv1.y = 0.5f + visible * 0.5f;
    }
}

void DrawBackdrop() {
    ImDrawList* drawList = ImGui::GetBackgroundDrawList();
    ImVec2 display = ImGui::GetIO().DisplaySize;

    if (g_background) {
        ImVec2 uv0;
        ImVec2 uv1;
        CalculateCoverUv(display, uv0, uv1);
        drawList->AddImage(g_background, ImVec2(0.0f, 0.0f), display, uv0, uv1, IM_COL32(255, 255, 255, 255));
        drawList->AddRectFilled(ImVec2(0.0f, 0.0f), display, IM_COL32(18, 5, 34, 30));
    } else {
        drawList->AddRectFilledMultiColor(ImVec2(0.0f, 0.0f), display,
                                          IM_COL32(18, 7, 34, 255), IM_COL32(52, 15, 84, 255),
                                          IM_COL32(28, 10, 52, 255), IM_COL32(8, 3, 18, 255));
    }

    drawList->AddRectFilledMultiColor(ImVec2(display.x * 0.28f, 0.0f), display,
                                      IM_COL32(0, 0, 0, 0), AccentU32(0.12f),
                                      IM_COL32(0, 0, 0, 0), AccentU32(0.05f));
}

void BeginCard(const char* id, ImVec2 size) {
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 14.0f);
    ImGui::BeginChild(id, size, ImGuiChildFlags_Border, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
}

void EndCard() {
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

bool PrimaryButton(const char* label, ImVec2 size) {
    ImVec4 accent = AccentColor();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(accent.x * 0.55f, accent.y * 0.55f, accent.z * 0.55f, 0.84f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(accent.x * 0.82f, accent.y * 0.82f, accent.z * 0.82f, 0.94f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(accent.x, accent.y, accent.z, 1.0f));
    bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleColor(3);
    return clicked;
}

ImVec4 LerpColor(ImVec4 from, ImVec4 to, float t) {
    return ImVec4(from.x + (to.x - from.x) * t, from.y + (to.y - from.y) * t,
                  from.z + (to.z - from.z) * t, from.w + (to.w - from.w) * t);
}

ImU32 ColorU32(ImVec4 color, float alpha) {
    return ImGui::ColorConvertFloat4ToU32(ImVec4(color.x, color.y, color.z, color.w * alpha));
}

struct PillLook {
    std::string text;
    ImVec4 color;
};

PillLook ConnectionLook(const job_feed::FeedStatus& feed, const std::vector<job_feed::ClientInfo>& clients) {
    size_t inGame = 0;
    for (const job_feed::ClientInfo& client : clients) {
        if (client.state == job_feed::ClientState::InGame) ++inGame;
    }
    if (!feed.ready) return PillLook{"STARTING", ImVec4(1.00f, 0.82f, 0.40f, 1.0f)};
    if (clients.empty()) return PillLook{"NO CLIENT", ImVec4(0.66f, 0.62f, 0.76f, 1.0f)};
    if (inGame > 0) {
        char text[32];
        std::snprintf(text, sizeof(text), "%zu IN GAME", inGame);
        return PillLook{text, ImVec4(0.45f, 1.00f, 0.72f, 1.0f)};
    }
    return PillLook{"IN MENU", ImVec4(0.56f, 0.78f, 1.00f, 1.0f)};
}

void DrawConnectionPill(const job_feed::FeedStatus& feed, const std::vector<job_feed::ClientInfo>& clients, float width) {
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    const PillLook look = ConnectionLook(feed, clients);
    const float blend = 1.0f - std::exp(-ImGui::GetIO().DeltaTime * 10.0f);
    g_pillColor = LerpColor(g_pillColor, look.color, blend);

    const ImVec2 min(width - 340.0f, 15.0f);
    const ImVec2 max = min + ImVec2(132.0f, 26.0f);
    drawList->AddRectFilled(min, max, ColorU32(g_pillColor, 0.16f), 13.0f);
    drawList->AddRect(min, max, ColorU32(g_pillColor, 0.50f), 13.0f, 0, 1.0f);

    const float pulse = 0.5f + 0.5f * std::sin(g_uiTime * 3.0f);
    const ImVec2 dot = min + ImVec2(16.0f, 13.0f);
    drawList->AddCircleFilled(dot, 4.0f + pulse * 3.0f, ColorU32(g_pillColor, 0.10f + 0.20f * (1.0f - pulse)), 16);
    drawList->AddCircleFilled(dot, 3.5f, ColorU32(g_pillColor, 1.0f), 16);
    drawList->AddText(g_fontSmall, 11.0f, min + ImVec2(28.0f, 7.0f), IM_COL32(250, 248, 255, 255), look.text.c_str());
}

void DrawPowerGlyph(ImDrawList* drawList, ImVec2 center, ImU32 color) {
    drawList->PathArcTo(center, 8.5f, -kPi * 0.5f + 0.45f, kPi * 1.5f - 0.45f, 24);
    drawList->PathStroke(color, 0, 2.0f);
    drawList->AddLine(center + ImVec2(0.0f, -9.0f), center + ImVec2(0.0f, -1.0f), color, 2.0f);
}

void DrawTopBar(const job_feed::FeedStatus& feed, const std::vector<job_feed::ClientInfo>& clients) {
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    const float width = ImGui::GetWindowWidth();

    drawList->AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(width, kTopBarHeight), IM_COL32(12, 5, 24, 142));
    drawList->AddLine(ImVec2(0.0f, kTopBarHeight - 1.0f), ImVec2(width, kTopBarHeight - 1.0f), AccentU32(0.28f), 1.0f);

    ImVec2 logoMin(18.0f, 11.0f);
    ImVec2 logoMax = logoMin + ImVec2(32.0f, 32.0f);
    drawList->AddRectFilled(logoMin, logoMax, AccentU32(0.95f), 10.0f);
    drawList->AddText(g_fontBold, 21.0f, logoMin + ImVec2(9.0f, 4.0f), IM_COL32(255, 255, 255, 255), "S");

    drawList->AddText(g_fontBold, 21.0f, ImVec2(62.0f, 9.0f), IM_COL32(250, 248, 255, 255), "skyro.wtf");
    drawList->AddText(g_fontSmall, 11.0f, ImVec2(63.0f, 34.0f), IM_COL32(180, 166, 202, 255), "TP GUARD BI PASS");

    DrawConnectionPill(feed, clients, width);

    ImVec2 powerPos(width - 196.0f, 14.0f);
    ImVec2 powerCenter = powerPos + ImVec2(15.0f, 14.0f);
    if (g_serverPulse > 0.0f) {
        drawList->AddCircle(powerCenter, 15.0f + (1.0f - g_serverPulse) * 9.0f,
                            AccentU32(g_serverPulse * 0.30f), 28, 1.0f);
        g_serverPulse -= ImGui::GetIO().DeltaTime * 2.0f;
        if (g_serverPulse < 0.0f) g_serverPulse = 0.0f;
    }

    ImGui::SetCursorScreenPos(powerPos);
    if (ImGui::InvisibleButton("##power", ImVec2(30.0f, 28.0f))) {
        g_serverOn = !g_serverOn;
        g_serverPulse = 1.0f;
        g_autoStopTimer = 0.0f;
    }
    bool powerHovered = ImGui::IsItemHovered();
    ImU32 powerColor = g_serverOn ? AccentU32(0.98f)
                                  : (powerHovered ? IM_COL32(220, 210, 238, 240) : IM_COL32(190, 178, 210, 220));
    if (powerHovered) {
        drawList->AddRectFilled(powerPos, powerPos + ImVec2(30.0f, 28.0f), IM_COL32(255, 255, 255, 18), 7.0f);
    }
    DrawPowerGlyph(drawList, powerCenter, powerColor);
    drawList->AddText(g_fontSmall, 10.0f, powerPos + ImVec2(34.0f, 8.0f),
                      g_serverOn ? IM_COL32(170, 255, 210, 255) : IM_COL32(160, 148, 182, 255),
                      g_serverOn ? "ON" : "OFF");

    ImVec2 topPos(width - 142.0f, 14.0f);
    ImGui::SetCursorScreenPos(topPos);
    if (ImGui::InvisibleButton("##topmost", ImVec2(38.0f, 28.0f))) {
        g_topMost = !g_topMost;
        ApplyTopMost();
    }
    bool topHovered = ImGui::IsItemHovered();
    drawList->AddRectFilled(topPos, topPos + ImVec2(38.0f, 28.0f),
                            g_topMost ? AccentU32(0.84f)
                                      : (topHovered ? IM_COL32(255, 255, 255, 28) : IM_COL32(255, 255, 255, 12)), 7.0f);
    drawList->AddText(g_fontSmall, 11.0f, topPos + ImVec2(9.0f, 8.0f),
                      g_topMost ? IM_COL32(255, 255, 255, 255) : IM_COL32(210, 200, 228, 230), "TOP");

    ImVec2 closePos(width - 50.0f, 14.0f);
    ImGui::SetCursorScreenPos(closePos);
    if (ImGui::InvisibleButton("##close", ImVec2(30.0f, 28.0f))) PostMessageW(g_window, WM_CLOSE, 0, 0);
    bool closeHovered = ImGui::IsItemHovered();
    drawList->AddRectFilled(closePos, closePos + ImVec2(30.0f, 28.0f),
                            closeHovered ? IM_COL32(236, 68, 110, 155) : IM_COL32(255, 255, 255, 12), 7.0f);
    drawList->AddText(g_fontBold, 16.0f, closePos + ImVec2(9.0f, 3.0f), IM_COL32(255, 245, 250, 255), "x");
}

std::string ShortJob(const std::string& jobId) {
    if (jobId.size() <= 18) return jobId;
    return jobId.substr(0, 8) + "..." + jobId.substr(jobId.size() - 8);
}

bool IsActiveJob(const std::vector<job_feed::ActiveJob>& active, const std::string& jobId) {
    for (const job_feed::ActiveJob& entry : active) {
        if (entry.jobId == jobId) return true;
    }
    return false;
}

ImVec4 StateColor(job_feed::ClientState state) {
    switch (state) {
        case job_feed::ClientState::InGame:   return ImVec4(0.45f, 1.00f, 0.72f, 1.0f);
        case job_feed::ClientState::Menu:     return ImVec4(0.56f, 0.78f, 1.00f, 1.0f);
        case job_feed::ClientState::Starting: return ImVec4(1.00f, 0.82f, 0.40f, 1.0f);
        case job_feed::ClientState::NoLog:    return ImVec4(1.00f, 0.50f, 0.56f, 1.0f);
    }
    return ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
}

const char* StateLabel(job_feed::ClientState state) {
    switch (state) {
        case job_feed::ClientState::InGame:   return "IN GAME";
        case job_feed::ClientState::Menu:     return "MENU";
        case job_feed::ClientState::Starting: return "STARTING";
        case job_feed::ClientState::NoLog:    return "NO LOG";
    }
    return "";
}

std::string FormatElapsed(ULONGLONG milliseconds) {
    const unsigned long long seconds = milliseconds / 1000;
    char buffer[32];
    if (seconds >= 3600) {
        std::snprintf(buffer, sizeof(buffer), "%llu:%02llu:%02llu", seconds / 3600, (seconds / 60) % 60, seconds % 60);
    } else {
        std::snprintf(buffer, sizeof(buffer), "%02llu:%02llu", seconds / 60, seconds % 60);
    }
    return buffer;
}

// Small filled circle at the start of the next line item.
void DrawDot(ImVec4 color, float radius) {
    const float lineHeight = ImGui::GetTextLineHeight();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddCircleFilled(origin + ImVec2(radius + 1.0f, lineHeight * 0.5f), radius,
                                                ColorU32(color, 1.0f), 12);
    ImGui::Dummy(ImVec2(radius * 2.0f + 2.0f, lineHeight));
    ImGui::SameLine(0.0f, 6.0f);
}

void DrawConnectionCard(const job_feed::FeedStatus& feed, const std::vector<job_feed::ClientInfo>& clients,
                        const std::vector<job_feed::CapturedJob>& jobs, size_t inGameCount) {
    constexpr size_t kMaxRows = 6;
    const size_t shown = std::min(clients.size(), kMaxRows);
    const float rowsHeight = static_cast<float>(std::max<size_t>(shown, 1)) * 27.0f +
                             (clients.size() > kMaxRows ? 27.0f : 0.0f);

    const ImVec4 red(1.00f, 0.50f, 0.56f, 1.0f);
    const ImVec4 amber(1.00f, 0.82f, 0.40f, 1.0f);
    const ImVec4 green(0.45f, 1.00f, 0.72f, 1.0f);
    const ImVec4 blue(0.56f, 0.78f, 1.00f, 1.0f);
    const ImVec4 grey(0.66f, 0.62f, 0.76f, 1.0f);

    BeginCard("connection_card", ImVec2(-1.0f, 120.0f + rowsHeight));
    ImGui::TextColored(AccentColor(), "CONNECTION");

    if (!feed.logFolderFound) {
        DrawDot(red, 4.0f);
        ImGui::TextColored(red, "Roblox logs folder not found: %s", job_feed::WideToUtf8Small(feed.folder).c_str());
    } else if (!feed.ready) {
        DrawDot(amber, 4.0f);
        ImGui::TextColored(amber, "Reading Roblox logs...");
    } else if (clients.empty()) {
        DrawDot(grey, 4.0f);
        ImGui::TextColored(grey, "No Roblox client running. Start one and join a server.");
    } else if (inGameCount > 0) {
        DrawDot(green, 4.0f);
        ImGui::TextColored(green, "Connected: %zu client(s) in a game", inGameCount);
    } else {
        DrawDot(blue, 4.0f);
        ImGui::TextColored(blue, "Roblox running, no client in a game (menu)");
    }

    char lastCapture[32] = "none yet";
    if (!jobs.empty()) {
        std::snprintf(lastCapture, sizeof(lastCapture), "%02d:%02d:%02d",
                      jobs.front().seenAt.wHour, jobs.front().seenAt.wMinute, jobs.front().seenAt.wSecond);
    }
    ImGui::TextDisabled("Watching %zu Player log(s). Last capture: %s", feed.logsWatched, lastCapture);
    ImGui::TextDisabled("Captured %zu   In game %zu   Auto-join %s", jobs.size(), inGameCount, g_autoJoin ? "ON" : "OFF");

    const ULONGLONG nowTick = GetTickCount64();
    for (size_t i = 0; i < shown; ++i) {
        const job_feed::ClientInfo& client = clients[i];
        const ImVec4 color = StateColor(client.state);
        DrawDot(color, 4.0f);
        ImGui::Text("Client %zu   pid %lu", i + 1, static_cast<unsigned long>(client.pid));
        ImGui::SameLine(0.0f, 14.0f);
        ImGui::TextColored(color, "%s", StateLabel(client.state));
        if (client.state == job_feed::ClientState::InGame) {
            const ULONGLONG elapsed = nowTick >= client.joinedTick ? nowTick - client.joinedTick : 0;
            ImGui::SameLine(0.0f, 14.0f);
            ImGui::TextDisabled("job %s  place %llu  %s%s", ShortJob(client.jobId).c_str(),
                                static_cast<unsigned long long>(client.placeId), FormatElapsed(elapsed).c_str(),
                                client.joinSeenLive ? "" : " (before start)");
        } else if (client.state == job_feed::ClientState::Starting) {
            ImGui::SameLine(0.0f, 14.0f);
            ImGui::TextDisabled("waiting for its log file");
        }
    }
    if (clients.size() > kMaxRows) ImGui::TextDisabled("+%zu more", clients.size() - kMaxRows);
    EndCard();
}

// Full-window loading screen. Stays until the feed is ready, then fades out over a few frames.
void DrawLoadingScreen(const job_feed::FeedStatus& feed, size_t clientCount, float alpha) {
    ImDrawList* drawList = ImGui::GetForegroundDrawList();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const ImVec2 center = display * 0.5f;
    const ImVec4 accent = AccentColor();
    const int textAlpha = static_cast<int>(255.0f * alpha);

    drawList->AddRectFilled(ImVec2(0.0f, 0.0f), display, IM_COL32(10, 4, 20, static_cast<int>(226.0f * alpha)));

    const ImVec2 logoMin = center + ImVec2(-30.0f, -118.0f);
    drawList->AddRectFilled(logoMin, logoMin + ImVec2(60.0f, 60.0f), ColorU32(accent, alpha), 16.0f);
    drawList->AddText(g_fontBold, 30.0f, logoMin + ImVec2(19.0f, 11.0f), IM_COL32(255, 255, 255, textAlpha), "S");

    const ImVec2 spinner = center + ImVec2(0.0f, -20.0f);
    drawList->AddCircle(spinner, 22.0f, ColorU32(accent, 0.18f * alpha), 48, 3.0f);
    const float start = g_uiTime * 5.0f;
    drawList->PathArcTo(spinner, 22.0f, start, start + kPi * 1.4f, 40);
    drawList->PathStroke(ColorU32(accent, alpha), 0, 3.0f);

    auto drawCentered = [drawList, &center](ImFont* font, float size, float y, ImU32 color, const char* text) {
        const ImVec2 textSize = font->CalcTextSizeA(size, 1.0e9f, 0.0f, text);
        drawList->AddText(font, size, ImVec2(center.x - textSize.x * 0.5f, y), color, text);
    };
    drawCentered(g_fontBold, 18.0f, center.y + 14.0f, IM_COL32(250, 248, 255, textAlpha), "skyro.wtf");

    char status[96];
    if (feed.ready) {
        std::snprintf(status, sizeof(status), "Feed ready: %zu log(s), %zu client(s)", feed.logsWatched, clientCount);
    } else {
        std::snprintf(status, sizeof(status), "Reading Roblox logs...");
    }
    drawCentered(g_fontSmall, 13.0f, center.y + 40.0f, IM_COL32(180, 166, 202, textAlpha), status);

    const float barWidth = 220.0f;
    const ImVec2 barMin(center.x - barWidth * 0.5f, center.y + 68.0f);
    drawList->AddRectFilled(barMin, barMin + ImVec2(barWidth, 4.0f), IM_COL32(255, 255, 255, static_cast<int>(26.0f * alpha)), 2.0f);
    if (feed.ready) {
        drawList->AddRectFilled(barMin, barMin + ImVec2(barWidth, 4.0f), ColorU32(accent, alpha), 2.0f);
    } else {
        const float segment = 70.0f;
        const float sweep = std::fmod(g_uiTime * 0.9f, 1.0f);
        const float left = std::max(barMin.x, barMin.x + (barWidth + segment) * sweep - segment);
        const float right = std::min(barMin.x + barWidth, barMin.x + (barWidth + segment) * sweep);
        if (right > left) {
            drawList->AddRectFilled(ImVec2(left, barMin.y), ImVec2(right, barMin.y + 4.0f), ColorU32(accent, alpha), 2.0f);
        }
    }
}

void DrawJobsTable(const std::vector<job_feed::CapturedJob>& jobs, const std::vector<job_feed::ActiveJob>& active) {
    if (jobs.empty()) {
        ImGui::TextDisabled("No new JobIds yet. Only joins made after this window opened are listed.");
        return;
    }
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp;
    if (!ImGui::BeginTable("jobs_table", 4, flags)) return;
    ImGui::TableSetupColumn("TIME", ImGuiTableColumnFlags_WidthFixed, 62.0f);
    ImGui::TableSetupColumn("PLACE", ImGuiTableColumnFlags_WidthFixed, 96.0f);
    ImGui::TableSetupColumn("JOB", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("ACTIONS", ImGuiTableColumnFlags_WidthFixed, 118.0f);

    for (const job_feed::CapturedJob& job : jobs) {
        ImGui::TableNextRow();
        ImGui::PushID(static_cast<int>(job.seq & 0x7fffffffULL));

        ImGui::TableSetColumnIndex(0);
        ImGui::Text("%02d:%02d:%02d", job.seenAt.wHour, job.seenAt.wMinute, job.seenAt.wSecond);

        ImGui::TableSetColumnIndex(1);
        ImGui::Text("%llu", static_cast<unsigned long long>(job.placeId));

        ImGui::TableSetColumnIndex(2);
        ImGui::TextUnformatted(ShortJob(job.jobId).c_str());
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\nlog: %s", job.jobId.c_str(), job.logName.c_str());
        if (IsActiveJob(active, job.jobId)) {
            ImGui::TextColored(ImVec4(0.66f, 1.0f, 0.82f, 1.0f), "in game");
        } else if (job.sent) {
            ImGui::TextDisabled("sent");
        }

        ImGui::TableSetColumnIndex(3);
        if (ImGui::SmallButton("JOIN")) {
            g_feed.JoinJob(job.seq, g_delaySeconds, g_retryCount);
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("COPY")) {
            ImGui::SetClipboardText(job.jobId.c_str());
        }
        ImGui::PopID();
    }
    ImGui::EndTable();
}

void DrawInterface() {
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(static_cast<float>(g_windowWidth), static_cast<float>(g_windowHeight)));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::Begin("##skyro-shell", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                 ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::PopStyleColor();

    const std::vector<job_feed::CapturedJob> jobs = g_feed.Jobs();
    const job_feed::FeedStatus feed = g_feed.Status();
    const std::vector<job_feed::ClientInfo> clients = g_feed.Clients();
    const std::vector<job_feed::ActiveJob> active = g_feed.ActiveJobs();

    const float dt = ImGui::GetIO().DeltaTime;
    g_uiTime += dt;
    if (!g_loadDone && feed.ready && g_uiTime >= kMinLoadingSeconds) g_loadDone = true;
    g_loadAlpha += ((g_loadDone ? 0.0f : 1.0f) - g_loadAlpha) * (1.0f - std::exp(-dt * 7.0f));
    if (g_loadDone && g_loadAlpha < 0.01f) g_loadAlpha = 0.0f;

    DrawTopBar(feed, clients);

    const ImVec2 contentStart(20.0f, kTopBarHeight + 16.0f);
    const ImVec2 contentSize(g_windowWidth - 40.0f, g_windowHeight - kTopBarHeight - 32.0f);
    const ImVec2 contentEnd = contentStart + contentSize;

    g_scrollMax = std::max(0.0f, g_contentHeight - contentSize.y);
    if (ImGui::IsMouseHoveringRect(contentStart, contentEnd)) {
        g_scrollTarget = std::clamp(g_scrollTarget - g_pendingWheel * kScrollStep, 0.0f, g_scrollMax);
    }
    g_pendingWheel = 0.0f;

    const float blend = 1.0f - std::exp(-ImGui::GetIO().DeltaTime * kScrollSmoothing);
    g_scrollCurrent += (g_scrollTarget - g_scrollCurrent) * blend;
    if (std::fabs(g_scrollTarget - g_scrollCurrent) < 0.15f) g_scrollCurrent = g_scrollTarget;
    g_scrollTarget = std::clamp(g_scrollTarget, 0.0f, g_scrollMax);
    g_scrollCurrent = std::clamp(g_scrollCurrent, 0.0f, g_scrollMax);

    if (g_autoStopTimer > 0.0f) {
        g_autoStopTimer -= ImGui::GetIO().DeltaTime;
        if (g_autoStopTimer <= 0.0f) {
            g_autoStopTimer = 0.0f;
            g_serverOn = false;
            g_serverPulse = 1.0f;
            g_scriptMessage = "Join sent. Power is off until you turn it on again.";
        }
    }

    g_delaySeconds = std::clamp(g_delaySeconds, kMinDelaySeconds, kMaxDelaySeconds);
    g_retryCount = std::clamp(g_retryCount, kMinRetryCount, kMaxRetryCount);

    g_feed.Tick(g_serverOn && g_autoJoin, g_delaySeconds, g_retryCount);

    ImGui::SetCursorScreenPos(contentStart);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::BeginChild("content", contentSize, 0,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::SetScrollY(g_scrollCurrent);

    ImGui::TextColored(AccentColor(), "TP GUARD BI PASS");
    ImGui::PushFont(g_fontBold);
    ImGui::Text("Odyssey Rejoin");
    ImGui::PopFont();
    ImGui::TextDisabled("Reads JobIds from your Roblox logs and deep-links them.");
    ImGui::Spacing();

    DrawConnectionCard(feed, clients, jobs, active.size());
    ImGui::Spacing();

    const float halfWidth = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    const float cardHeight = 204.0f;

    BeginCard("timing_card", ImVec2(halfWidth, cardHeight));
    ImGui::TextColored(AccentColor(), "TIMING");
    ImGui::Text("Delay Between Each Join");
    ImGui::SetNextItemWidth(-70.0f);
    ImGui::InputFloat("##delay", &g_delaySeconds, 0.01f, 0.01f, "%.2f", ImGuiInputTextFlags_CharsDecimal);
    ImGui::TextDisabled("seconds, retries wait this long");
    ImGui::Text("Retry");
    ImGui::SetNextItemWidth(-70.0f);
    ImGui::InputInt("##retry", &g_retryCount, 0, 0);
    ImGui::TextDisabled("attempts per deep link");
    EndCard();

    ImGui::SameLine();

    BeginCard("control_card", ImVec2(-1.0f, cardHeight));
    ImGui::TextColored(AccentColor(), "CONTROL");
    ImGui::Checkbox("Auto-join new JobIds", &g_autoJoin);
    ImGui::TextDisabled(g_serverOn ? "Power ON: each new JobId is joined once."
                                   : "Power OFF: auto-join is paused.");
    ImGui::Spacing();

    ImGui::BeginDisabled(!g_serverOn);
    if (g_rejoinPulse > 0.0f) {
        ImVec2 buttonMin = ImGui::GetCursorScreenPos();
        ImVec2 buttonMax = buttonMin + ImVec2(ImGui::GetContentRegionAvail().x, 34.0f);
        ImGui::GetWindowDrawList()->AddRect(buttonMin, buttonMax, AccentU32(g_rejoinPulse * 0.55f), 9.0f, 0, 2.0f);
        g_rejoinPulse -= ImGui::GetIO().DeltaTime * 1.8f;
        if (g_rejoinPulse < 0.0f) g_rejoinPulse = 0.0f;
    }
    if (PrimaryButton("REJOIN", ImVec2(-1.0f, 34.0f))) {
        if (g_feed.RejoinCurrent(g_delaySeconds, g_retryCount)) {
            g_rejoinPulse = 1.0f;
            g_autoStopTimer = 1.2f;
        } else {
            g_scriptMessage = "No JobId yet - join a server in a Roblox client first.";
        }
    }
    ImGui::EndDisabled();

    ImGui::Spacing();

    if (g_scriptPulse > 0.0f) {
        ImVec2 buttonMin = ImGui::GetCursorScreenPos();
        ImVec2 buttonMax = buttonMin + ImVec2(ImGui::GetContentRegionAvail().x, 34.0f);
        ImGui::GetWindowDrawList()->AddRect(buttonMin, buttonMax, AccentU32(g_scriptPulse * 0.55f), 9.0f, 0, 2.0f);
        g_scriptPulse -= ImGui::GetIO().DeltaTime * 1.8f;
        if (g_scriptPulse < 0.0f) g_scriptPulse = 0.0f;
    }
    if (PrimaryButton("GET LUA SCRIPT", ImVec2(-1.0f, 34.0f))) {
        g_scriptMessage = WriteLuaScript()
                              ? "Saved to lua\\skyro_wtf.lua - put it in your auto execute folder."
                              : "Could not write lua\\skyro_wtf.lua.";
        g_scriptPulse = 1.0f;
    }
    EndCard();

    ImGui::Spacing();

    ImGui::TextColored(AccentColor(), "CAPTURED JOBS (%zu)", jobs.size());
    ImGui::SameLine(ImGui::GetContentRegionAvail().x - 56.0f);
    if (ImGui::SmallButton("CLEAR")) {
        g_feed.ClearList();
        g_scriptMessage = "Job list cleared.";
    }
    DrawJobsTable(jobs, active);

    ImGui::Spacing();

    if (!feed.lastMessage.empty()) ImGui::TextDisabled("%s", feed.lastMessage.c_str());
    if (!g_scriptMessage.empty()) ImGui::TextDisabled("%s", g_scriptMessage.c_str());

    ImGui::Spacing();

    BeginCard("aj_list_card", ImVec2(-1.0f, 46.0f));
    ImGui::TextColored(AccentColor(), "SUPPORTED AJ LIST: ODYSEY (confirmed)");
    EndCard();

    g_contentHeight = std::max(contentSize.y, ImGui::GetCursorPosY() + 12.0f);

    ImGui::EndChild();
    ImGui::PopStyleColor();

    const float railX = contentStart.x + contentSize.x - 5.0f;
    const float trackTop = contentStart.y + 8.0f;
    const float trackBottom = contentEnd.y - 8.0f;
    const float trackHeight = trackBottom - trackTop;
    const float thumbHeight = std::max(28.0f, trackHeight * contentSize.y / std::max(1.0f, g_contentHeight));
    const float maxTravel = std::max(1.0f, trackHeight - thumbHeight);
    const float thumbY = trackTop + (g_scrollMax > 0.0f ? (g_scrollCurrent / g_scrollMax) : 0.0f) * maxTravel;

    ImGui::SetCursorScreenPos(ImVec2(railX - 6.0f, trackTop));
    if (ImGui::InvisibleButton("##scrollrail", ImVec2(12.0f, trackHeight))) {
        const float ratio = std::clamp((ImGui::GetMousePos().y - trackTop - thumbHeight * 0.5f) / maxTravel, 0.0f, 1.0f);
        g_scrollTarget = ratio * g_scrollMax;
    }
    bool railHovered = ImGui::IsItemHovered();
    bool railActive = ImGui::IsItemActive();
    if (railActive) {
        const float ratio = std::clamp((ImGui::GetMousePos().y - trackTop - thumbHeight * 0.5f) / maxTravel, 0.0f, 1.0f);
        g_scrollTarget = ratio * g_scrollMax;
        g_scrollCurrent = g_scrollTarget;
    }

    ImDrawList* drawList = ImGui::GetWindowDrawList();
    drawList->AddRectFilled(ImVec2(railX - 2.0f, trackTop), ImVec2(railX + 2.0f, trackBottom), IM_COL32(255, 255, 255, 16), 2.0f);
    drawList->AddRectFilled(ImVec2(railX - 2.0f, thumbY), ImVec2(railX + 2.0f, thumbY + thumbHeight),
                            railActive ? AccentU32(1.0f) : (railHovered ? AccentU32(0.78f) : AccentU32(0.48f)), 2.0f);

    if (g_loadAlpha > 0.0f) DrawLoadingScreen(feed, clients.size(), g_loadAlpha);
    ImGui::End();
}

}  // namespace

LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_MOUSEWHEEL) {
        g_pendingWheel += static_cast<float>(GET_WHEEL_DELTA_WPARAM(wparam)) / static_cast<float>(WHEEL_DELTA);
    }
    if (ImGui_ImplWin32_WndProcHandler(hwnd, message, wparam, lparam)) return 1;

    switch (message) {
        case WM_NCHITTEST: {
            POINT point{static_cast<int>(static_cast<short>(LOWORD(lparam))),
                        static_cast<int>(static_cast<short>(HIWORD(lparam)))};
            ScreenToClient(hwnd, &point);
            if (point.y >= 0 && point.y < kTopBarHeight && point.x >= 0 && point.x < g_windowWidth - 210)
                return HTCAPTION;
            return DefWindowProcW(hwnd, message, wparam, lparam);
        }
        case WM_SIZE:
            if (wparam == SIZE_MINIMIZED) return 0;
            g_resizeWidth = LOWORD(lparam);
            g_resizeHeight = HIWORD(lparam);
            g_windowWidth = static_cast<int>(g_resizeWidth);
            g_windowHeight = static_cast<int>(g_resizeHeight);
            UpdateWindowRegion();
            return 0;
        case WM_SYSCOMMAND:
            if ((wparam & 0xfff0) == SC_KEYMENU) return 0;
            break;
        case WM_KEYDOWN:
            if (wparam == VK_ESCAPE) {
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    SetProcessDPIAware();

    Gdiplus::GdiplusStartupInput gdiplusInput;
    if (Gdiplus::GdiplusStartup(&g_gdiplusToken, &gdiplusInput, nullptr) != Gdiplus::Ok) return 1;

    WNDCLASSW windowClass = {};
    windowClass.style = CS_HREDRAW | CS_VREDRAW;
    windowClass.lpfnWndProc = WndProc;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursor(nullptr, IDC_ARROW);
    windowClass.lpszClassName = L"SkyroWtfGuiWindow";
    if (!RegisterClassW(&windowClass)) {
        Gdiplus::GdiplusShutdown(g_gdiplusToken);
        return 1;
    }

    const int startX = (GetSystemMetrics(SM_CXSCREEN) - kWindowWidth) / 2;
    const int startY = (GetSystemMetrics(SM_CYSCREEN) - kWindowHeight) / 2;
    g_window = CreateWindowExW(WS_EX_LAYERED, windowClass.lpszClassName, L"skyro.wtf",
                               WS_POPUP, startX, startY, kWindowWidth, kWindowHeight,
                               nullptr, nullptr, instance, nullptr);
    if (!g_window) {
        Gdiplus::GdiplusShutdown(g_gdiplusToken);
        return 1;
    }

    ApplyWindowEffects();
    if (!CreateDeviceD3D(g_window)) {
        CleanupDeviceD3D();
        DestroyWindow(g_window);
        Gdiplus::GdiplusShutdown(g_gdiplusToken);
        return 1;
    }
    LoadBackgroundTexture();

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ApplyTheme();
    LoadFonts();

    ImGui_ImplWin32_Init(g_window);
    ImGui_ImplDX11_Init(g_device, g_context);

    g_feed.Start();

    ShowWindow(g_window, SW_SHOW);
    UpdateWindow(g_window);

    bool running = true;
    while (running) {
        MSG message = {};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
            if (message.message == WM_QUIT) running = false;
        }
        if (!running) break;

        if (g_resizeWidth != 0 && g_resizeHeight != 0) {
            CleanupRenderTarget();
            g_swapChain->ResizeBuffers(0, g_resizeWidth, g_resizeHeight, DXGI_FORMAT_UNKNOWN, 0);
            g_resizeWidth = 0;
            g_resizeHeight = 0;
            CreateRenderTarget();
        }

        RenderBlur();
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        ApplyTheme();
        DrawBackdrop();
        DrawInterface();
        ImGui::Render();

        g_context->OMSetRenderTargets(1, &g_renderTarget, nullptr);
        const float clearColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        g_context->ClearRenderTargetView(g_renderTarget, clearColor);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_swapChain->Present(1, 0);
    }

    g_feed.Stop();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    CleanupDeviceD3D();
    DestroyWindow(g_window);
    UnregisterClassW(windowClass.lpszClassName, instance);
    Gdiplus::GdiplusShutdown(g_gdiplusToken);
    return 0;
}
