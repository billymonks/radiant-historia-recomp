/*
 * rh_pc's launcher, settings window and pause menu (Dear ImGui).
 *
 * The SDL backend sends events to EventHook while a menu is up and calls DrawHook before each frame
 * is shown (sdl_platform.h). The launcher runs its own loop, the pause menu one over the stopped
 * game (Port_Redraw).
 *
 * Settings are edited in a copy (ui.edit), applied as they change (Port_ApplyConfig) and saved when
 * the window closes.
 */
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sys/stat.h>

#include "imgui.h"
#include "imgui_impl_sdl2.h"
#include "imgui_impl_sdlrenderer2.h"
#include "imgui_impl_opengl3.h"
#ifdef RH_VULKAN
#include "vk_core.h" /* first: the window system's Vulkan types */
#include "imgui_impl_vulkan.h"
#ifdef RH_D3D
#include <d3d11.h>
#include "imgui_impl_dx11.h"
#endif
#endif

extern "C" {
#include "port/log.h"
#include "port/platform.h"
#include "port/port.h"
}
#include "frontend.h"
#include "png_write.h"
#include "sdl_platform.h"
extern "C" {
#include "gl_gpu.h"
}

namespace {

enum Screen { SCREEN_NONE, SCREEN_LAUNCHER, SCREEN_SETTINGS, SCREEN_PAUSE, SCREEN_STATES };
enum Backend { BACKEND_NONE, BACKEND_SDL, BACKEND_GL, BACKEND_VK, BACKEND_DX };
enum Tab { TAB_GENERAL, TAB_CONTROLS, TAB_GRAPHICS, TAB_SOUND, TAB_COUNT };

struct Ui {
    bool init;
    Screen screen, settingsFrom;
    PortConfig edit;
    bool dirty;
    /* rebinding: -1 none, else action * 4 + slot (0, 1 keyboard; 2, 3 pad) */
    int capture;
    Uint32 captureStart;
    bool waitPadRelease;
    /* launcher */
    char rom[1024];
    int romState;
    FrontendMsg romMsg;
    bool romBefore; /* romMsg is why the ROM of the last run cannot be used */
    bool romHashPending;
    bool start, exit;
    bool pathPrompt;
    char pathBuf[1024];
    char pendingRom[1024];
    int pendingState; /* -1 while the check runs (Frontend_RomJob*) */
    float pendingProgress;
    FrontendMsg pendingMsg;
    bool openRomPopup;
    /* the game module's build (RH_GAME_MODULE): -1 while it runs, 0 failed */
    bool openBuildPopup;
    int buildState;
    float buildProgress;
    char buildText[1000];
    char buildModule[1100];
    /* pause */
    bool pauseDone;
    int pauseResult;
    /* save states */
    int statesTab, statesTabRequest;
    bool autosDirty; /* the autosaves listed again */
    int autoCount;
    int confirm; /* CONFIRM_*: the question asked, of confirmPath */
    bool openConfirm;
    char confirmPath[1100], confirmLabel[64];
    /* look */
    int scale; /* 1, or 2 in a tall window */
    bool fontReady;
    int backend; /* the renderer backend set up: BACKEND_* */
    bool focusFirst;
    int tab, tabRequest;
    int frames;
    /* RH_UI_SHOT (tests): the screen's picture saved after a few frames */
    const char *shotPath;
    int shotFrame;
    int shotCount;
};

Ui ui;

const char *T(const char *en) { return Frontend_Text(en); }

#ifndef RH_PC_VERSION
#define RH_PC_VERSION "unknown"
#endif

/* ---- Settings ---- */

void Apply() {
    Port_ApplyConfig(&ui.edit);
    ui.dirty = true;
}

void Save() {
    if (!ui.dirty) return;
    if (Port_SaveConfig(&ui.edit, Port_ConfigPath())) ui.dirty = false;
}
/* ---- ImGui's default font and style, doubled in a tall window ---- */

/* The renderer backend for the presenter there is now (the hardware renderer swaps SDL's
 * renderer for an OpenGL context; ResetHook has let the old one go first) */
void ReleaseBackend() {
    if (ui.backend == BACKEND_SDL) ImGui_ImplSDLRenderer2_Shutdown();
    if (ui.backend == BACKEND_GL) ImGui_ImplOpenGL3_Shutdown();
#ifdef RH_VULKAN
    if (ui.backend == BACKEND_VK) {
        Vk_Flush(TRUE); /* nothing drawn with it still on its way */
        ImGui_ImplVulkan_Shutdown();
    }
#endif
#ifdef RH_D3D
    if (ui.backend == BACKEND_DX) ImGui_ImplDX11_Shutdown();
#endif
    ui.backend = BACKEND_NONE;
    ui.fontReady = false;
}

void ReleaseThumbs();

void ResetHook() {
    if (!ui.init) return;
    ReleaseThumbs(); /* the presenter's textures */
    ReleaseBackend();
}

/* The platform made its window again (sdl_platform.c, RemakeWindow): the menus' input side,
 * which holds the window, is started again on the new one */
void WindowHook(SDL_Window *window) {
    if (!ui.init) return;
    ImGui_ImplSDL2_Shutdown();
    ImGui_ImplSDL2_InitForOther(window);
}

bool EnsureBackend() {
    int want = Platform_VkActive() == 2 ? BACKEND_DX : Platform_VkActive() ? BACKEND_VK
               : PlatformSdl_Renderer() != NULL ? BACKEND_SDL : Platform_GlActive() ? BACKEND_GL : BACKEND_NONE;
    if (want == ui.backend) return want != BACKEND_NONE;
    ReleaseBackend();
    if (want == BACKEND_SDL && ImGui_ImplSDLRenderer2_Init(PlatformSdl_Renderer())) ui.backend = BACKEND_SDL;
    if (want == BACKEND_GL && ImGui_ImplOpenGL3_Init("#version 330 core")) ui.backend = BACKEND_GL;
#ifdef RH_VULKAN
    if (want == BACKEND_VK) {
        static VkFormat fmt;
        ImGui_ImplVulkan_InitInfo ii = {};
        fmt = gVk.swapFmt;
        ii.Instance = gVk.instance;
        ii.PhysicalDevice = gVk.phys;
        ii.Device = gVk.dev;
        ii.QueueFamily = gVk.family;
        ii.Queue = gVk.queue;
        ii.DescriptorPoolSize = 256; /* its font and the save states' pictures */
        ii.MinImageCount = 2;
        ii.ImageCount = gVk.nswap > 2 ? (uint32_t)gVk.nswap : 2;
        ii.UseDynamicRendering = true;
        ii.PipelineRenderingCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR;
        ii.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
        ii.PipelineRenderingCreateInfo.pColorAttachmentFormats = &fmt;
        if (ImGui_ImplVulkan_LoadFunctions(Vk_Loader, NULL) && ImGui_ImplVulkan_Init(&ii)) ui.backend = BACKEND_VK;
    }
#endif
#ifdef RH_D3D
    if (want == BACKEND_DX && ImGui_ImplDX11_Init((ID3D11Device *)gVk.d3dDevice, (ID3D11DeviceContext *)gVk.d3dContext))
        ui.backend = BACKEND_DX;
#endif
    return ui.backend != BACKEND_NONE;
}

void UpdateFonts() {
    int w = 0, h = 0;
    SDL_GetWindowSize(PlatformSdl_Window(), &w, &h);
    int scale = h >= 1000 ? 2 : 1;
    if (ui.fontReady && scale == ui.scale) return;
    ImGuiIO &io = ImGui::GetIO();
    if (ui.fontReady) {
        if (ui.backend == BACKEND_GL) ImGui_ImplOpenGL3_DestroyFontsTexture();
#ifdef RH_D3D
        else if (ui.backend == BACKEND_DX) ImGui_ImplDX11_InvalidateDeviceObjects();
#endif
#ifdef RH_VULKAN
        else if (ui.backend == BACKEND_VK) {
            Vk_Flush(TRUE);
            ImGui_ImplVulkan_DestroyFontsTexture();
        }
#endif
        else ImGui_ImplSDLRenderer2_DestroyFontsTexture();
    }
    io.Fonts->Clear();
    ImFontConfig c;
    c.SizePixels = 13.0f * (float)scale;
    io.FontDefault = io.Fonts->AddFontDefault(&c);
    if (ui.backend == BACKEND_GL) ImGui_ImplOpenGL3_CreateFontsTexture();
#ifdef RH_D3D
    else if (ui.backend == BACKEND_DX) ImGui_ImplDX11_CreateDeviceObjects();
#endif
#ifdef RH_VULKAN
    else if (ui.backend == BACKEND_VK) ImGui_ImplVulkan_CreateFontsTexture();
#endif
    else ImGui_ImplSDLRenderer2_CreateFontsTexture();
    ImGuiStyle st;
    ImGui::StyleColorsDark(&st);
    st.ScaleAllSizes((float)scale);
    ImGui::GetStyle() = st;
    ui.scale = scale;
    ui.fontReady = true;
}

/* ---- Input capture (rebinding) ---- */

bool AnyPadHeld() {
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        SDL_GameController *p = SDL_GameControllerFromInstanceID(SDL_JoystickGetDeviceInstanceID(i));
        if (p == NULL) continue;
        for (int b = 0; b < SDL_CONTROLLER_BUTTON_MAX; b++)
            if (SDL_GameControllerGetButton(p, (SDL_GameControllerButton)b)) return true;
        if (SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 8000 ||
            SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 8000)
            return true;
    }
    return false;
}

char *SlotOf(int capture) {
    int a = capture / 4, s = capture % 4;
    return s < 2 ? ui.edit.bind.key[a][s] : ui.edit.bind.pad[a][s - 2];
}

void SetCaptured(const char *name) {
    snprintf(SlotOf(ui.capture), PORT_BIND_NAME, "%s", name);
    if (ui.capture % 4 >= 2) ui.waitPadRelease = true;
    ui.capture = -1;
    Apply();
}

/* TRUE: the event was the capture's */
bool Capture(const SDL_Event *e) {
    bool pad = ui.capture % 4 >= 2;
    if (e->type == SDL_KEYDOWN) {
        if (e->key.repeat) return true;
        SDL_Scancode sc = e->key.keysym.scancode;
        if (sc == SDL_SCANCODE_ESCAPE) {
            ui.capture = -1;
            return true;
        }
        if (!pad) {
            SetCaptured(SDL_GetScancodeName(sc));
        } else if (sc == SDL_SCANCODE_DELETE || sc == SDL_SCANCODE_BACKSPACE) {
            SetCaptured("");
        }
        return true;
    }
    if (e->type == SDL_KEYUP || e->type == SDL_TEXTINPUT) return true;
    if (!pad) return false; /* the pad still moves around the menu */
    if (e->type == SDL_CONTROLLERBUTTONDOWN) {
        SetCaptured(PlatformSdl_PadInputName(e->cbutton.button));
        return true;
    }
    if (e->type == SDL_CONTROLLERAXISMOTION && e->caxis.value > 16000 &&
        (e->caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT || e->caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT)) {
        SetCaptured(PlatformSdl_PadInputName(e->caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT
                                                 ? PLATFORM_SDL_PAD_TRIGGER_L
                                                 : PLATFORM_SDL_PAD_TRIGGER_R));
        return true;
    }
    return e->type == SDL_CONTROLLERBUTTONUP || e->type == SDL_CONTROLLERAXISMOTION;
}

int EventHook(const SDL_Event *e) {
    if (ui.screen == SCREEN_NONE) return 0;
    if (ui.capture >= 0 && Capture(e)) return 1;
    ImGui_ImplSDL2_ProcessEvent(e);
    return 1;
}

/* ---- Widgets ---- */

float Px() { return ImGui::GetFontSize(); }

/* A button's width: ems, or more if its text needs it */
float BtnW(float ems, const char *text) {
    float w = Px() * ems, need = ImGui::CalcTextSize(text).x + ImGui::GetStyle().FramePadding.x * 2.0f;
    return need > w ? need : w;
}

bool Combo(const char *label, int *v, const char *const *items, int n) {
    bool changed = false;
    if (ImGui::BeginCombo(T(label), T(items[*v]))) {
        for (int i = 0; i < n; i++) {
            if (ImGui::Selectable(T(items[i]), i == *v)) {
                changed = i != *v;
                *v = i;
            }
            if (i == *v) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    return changed;
}

bool Check(const char *label, BOOL *v) {
    bool b = *v != 0;
    if (!ImGui::Checkbox(T(label), &b)) return false;
    *v = b ? TRUE : FALSE;
    return true;
}

void FullWindow(const char *name) {
    ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::Begin(name, NULL,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
}

/* ---- The launcher ---- */

/* The ROM checked: its copy in the app's folder kept, and used from there */
void UseRom(int state, const FrontendMsg *msg) {
    char path[1100];
    Frontend_RomJobFinish(TRUE, path, sizeof(path));
    snprintf(ui.rom, sizeof(ui.rom), "%s", path);
    ui.romMsg = *msg;
    ui.romBefore = false;
    ui.romState = state;
    snprintf(ui.edit.rom, sizeof(ui.edit.rom), "%s", path);
    Apply();
    Save();
}

/* The ROM picked checked and copied on a thread, the popup showing how far it is */
void CheckRom(const char *path) {
    snprintf(ui.pendingRom, sizeof(ui.pendingRom), "%s", path);
    ui.romHashPending = false; /* the remembered ROM's check, if it was running, stopped */
    Frontend_RomJobStart(path);
    ui.pendingState = -1;
    ui.pendingProgress = 0.0f;
    ui.openRomPopup = true;
}

void PickRom() {
    char path[1024] = "";
    int r = Frontend_PickRomFile(path, sizeof(path));
    if (r < 0) {
        snprintf(ui.pathBuf, sizeof(ui.pathBuf), "%s", ui.rom);
        ui.pathPrompt = true;
        return;
    }
    if (r == 0) return;
    CheckRom(path);
}

void RomPopups() {
    if (ui.openRomPopup) {
        ImGui::OpenPopup(T("ROM check"));
        ui.openRomPopup = false;
    }
    ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(vp->WorkSize.x * 0.7f, 0));
    if (ImGui::BeginPopupModal(T("ROM check"), NULL, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
        char msg[600];
        ImGui::TextWrapped("%s", ui.pendingRom);
        ImGui::Separator();
        if (ui.pendingState < 0)
            ui.pendingState = Frontend_RomJobPoll(&ui.pendingProgress, &ui.pendingMsg);
        Frontend_MsgText(&ui.pendingMsg, msg, sizeof(msg));
        if (ui.pendingState < 0) {
            ImGui::TextUnformatted(T("Checking the ROM..."));
            ImGui::ProgressBar(ui.pendingProgress, ImVec2(-1, 0));
            if (ImGui::Button(T("Cancel"))) {
                Frontend_RomJobFinish(FALSE, NULL, 0);
                ImGui::CloseCurrentPopup();
            }
        } else if (ui.pendingState == FRONTEND_ROM_VERIFIED) {
            UseRom(ui.pendingState, &ui.pendingMsg);
            ImGui::CloseCurrentPopup();
        } else if (ui.pendingState == FRONTEND_ROM_HEADER) {
            ImGui::TextWrapped("%s", msg);
            if (ImGui::Button(T("Use it anyway"))) {
                UseRom(ui.pendingState, &ui.pendingMsg);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button(T("Choose another"))) {
                Frontend_RomJobFinish(FALSE, NULL, 0);
                ImGui::CloseCurrentPopup();
            }
        } else {
            Frontend_RomJobFinish(FALSE, NULL, 0);
            ImGui::TextWrapped("%s", msg);
            if (ImGui::Button(T("OK"))) ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (ui.pathPrompt) {
        ImGui::OpenPopup(T("ROM path"));
        ui.pathPrompt = false;
    }
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(vp->WorkSize.x * 0.8f, 0));
    if (ImGui::BeginPopupModal(T("ROM path"), NULL, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
        ImGui::TextWrapped("%s", T("No file dialog was found (zenity or kdialog). Type the path of your Radiant "
                                 "Historia (USA) .nds file:"));
        ImGui::SetNextItemWidth(-1);
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        bool ok = ImGui::InputText("##path", ui.pathBuf, sizeof(ui.pathBuf), ImGuiInputTextFlags_EnterReturnsTrue);
        if (ImGui::Button(T("OK")) || ok) {
            CheckRom(ui.pathBuf);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(T("Cancel"))) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

#ifdef RH_GAME_MODULE
/* Start Game in a program that holds no translated code: the game starts once there is a
 * module of the ROM's code. The first time (and after an update that changes the translator)
 * it is built here, with a bar: some seconds. */
void StartGame() {
    char why[700];
    if (!Frontend_GameModulePath(ui.rom, ui.buildModule, sizeof(ui.buildModule), why, sizeof(why))) {
        ui.buildState = 0;
        snprintf(ui.buildText, sizeof(ui.buildText), "%s", why);
        ui.openBuildPopup = true;
        return;
    }
    if (Frontend_GameModuleReady(ui.buildModule)) {
        ui.start = true;
        return;
    }
    ui.buildState = -1;
    ui.buildProgress = 0.0f;
    ui.buildText[0] = '\0';
    Frontend_GameBuildStart(ui.rom, ui.buildModule);
    ui.openBuildPopup = true;
}

void BuildPopup() {
    if (ui.openBuildPopup) {
        ImGui::OpenPopup(T("Preparing game"));
        ui.openBuildPopup = false;
    }
    ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(vp->WorkSize.x * 0.7f, 0));
    if (ImGui::BeginPopupModal(T("Preparing game"), NULL, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
        if (ui.buildState < 0)
            ui.buildState = Frontend_GameBuildPoll(&ui.buildProgress, ui.buildText, sizeof(ui.buildText));
        if (ui.buildState < 0) {
            char pct[16];
            ImGui::TextWrapped("%s", T("The game's program is being translated from your ROM for this computer. This is "
                                     "done once, and takes a few seconds."));
            ImGui::Spacing();
            ImGui::Text("%s...", ui.buildText[0] ? ui.buildText : T("Starting"));
            snprintf(pct, sizeof(pct), "%d%%", (int)(ui.buildProgress * 100.0f));
            ImGui::ProgressBar(ui.buildProgress, ImVec2(-1, 0), pct);
            if (ImGui::Button(T("Cancel"))) {
                Frontend_GameBuildFinish();
                ImGui::CloseCurrentPopup();
            }
        } else if (ui.buildState == 1) {
            Frontend_GameBuildFinish();
            ui.start = true;
            ImGui::CloseCurrentPopup();
        } else {
            Frontend_GameBuildFinish();
            ImGui::TextWrapped("%s", T("The game could not be prepared."));
            ImGui::TextWrapped("%s", ui.buildText);
            if (ImGui::Button(T("OK"))) ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}
#else
void StartGame() { ui.start = true; }
void BuildPopup() {}
#endif

/* each language by its own name; the ID the same in all, so the focus stays */
void LanguageCombo(float w) {
    static const char *const kNames[] = {"English", "Español"};
    int lang = Frontend_Language();
    char label[64];
    snprintf(label, sizeof(label), "%s###language", T("Language"));
    ImGui::SetNextItemWidth(w);
    if (!ImGui::BeginCombo(label, kNames[lang - PORT_LANGUAGE_ENGLISH])) return;
    for (int l = PORT_LANGUAGE_ENGLISH; l <= PORT_LANGUAGE_SPANISH; l++) {
        if (ImGui::Selectable(kNames[l - PORT_LANGUAGE_ENGLISH], l == lang)) {
            ui.edit.language = l;
            Apply();
            Save();
        }
        if (l == lang) ImGui::SetItemDefaultFocus();
    }
    ImGui::EndCombo();
}

void LauncherScreen() {
    FullWindow("##launcher");
    ImGui::TextUnformatted("Radiant Historia");
    ImGui::Separator();
    ImGui::Spacing();

    float bw = Px() * 12.0f;
    bool canStart = ui.romState != FRONTEND_ROM_BAD && !ui.romHashPending;
    if (ui.focusFirst) ImGui::SetKeyboardFocusHere();
    if (!canStart) ImGui::BeginDisabled();
    /* (RH_LAUNCHER_START: Start Game pressed as soon as it can be, for a test of what follows) */
    static bool autoStart = getenv("RH_LAUNCHER_START") != NULL;
    bool pressed = ImGui::Button(T("Start Game"), ImVec2(bw, 0));
    if (autoStart && canStart) pressed = true, autoStart = false;
    if (pressed) StartGame();
    if (!canStart) ImGui::EndDisabled();
    if (ui.focusFirst && !canStart) ImGui::SetKeyboardFocusHere();
    if (ImGui::Button(T(ui.rom[0] ? "Change ROM..." : "Select ROM..."), ImVec2(bw, 0))) PickRom();
    if (ImGui::Button(T("Settings"), ImVec2(bw, 0))) {
        ui.settingsFrom = SCREEN_LAUNCHER;
        ui.screen = SCREEN_SETTINGS;
        ui.focusFirst = true;
    }
    if (ImGui::Button(T("Exit"), ImVec2(bw, 0))) ui.exit = true;
    ImGui::Spacing();
    LanguageCombo(bw);
    if (ui.screen == SCREEN_LAUNCHER && !ui.romHashPending) ui.focusFirst = false;

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::PushTextWrapPos(0.0f);
    if (ui.rom[0] == '\0') {
        ImGui::TextDisabled("%s", T("ROM: none selected"));
    } else {
        ImGui::TextDisabled("ROM: %s", ui.rom);
        char msg[600], line[700];
        Frontend_MsgText(&ui.romMsg, msg, sizeof(msg));
        snprintf(line, sizeof(line), ui.romBefore ? T("The ROM chosen before cannot be used: %s") : "%s", msg);
        ImGui::TextDisabled("%s", ui.romHashPending ? T("Checking...") : line);
    }
    ImGui::PopTextWrapPos();

    float lineH = ImGui::GetTextLineHeightWithSpacing();
    float y = ImGui::GetWindowHeight() - ImGui::GetStyle().WindowPadding.y - lineH;
    if (y > ImGui::GetCursorPosY()) ImGui::SetCursorPosY(y);
    ImGui::TextDisabled("rh_pc %s", RH_PC_VERSION);
    RomPopups();
    BuildPopup();
    ImGui::End();
}

/* ---- Settings ---- */

const char *PadLabel(const char *name, char *buf, size_t n) {
    /* SDL names a pad's buttons by their place on an Xbox pad */
    static const struct {
        const char *name, *label;
    } kLabels[] = {
        {"a", "Bottom (A)"},        {"b", "Right (B)"},           {"x", "Left (X)"},
        {"y", "Top (Y)"},           {"back", "Back/Select"},      {"start", "Start"},
        {"guide", "Guide/Home"},    {"leftstick", "L3"},          {"rightstick", "R3"},
        {"leftshoulder", "LB/L"},   {"rightshoulder", "RB/R"},    {"lefttrigger", "LT/ZL"},
        {"righttrigger", "RT/ZR"},  {"dpup", "D-pad up"},         {"dpdown", "D-pad down"},
        {"dpleft", "D-pad left"},   {"dpright", "D-pad right"},   {"misc1", "Share/Capture"},
        {"touchpad", "Touchpad"},
    };
    char part[PORT_BIND_NAME];
    const char *plus = strchr(name, '+');
    buf[0] = '\0';
    for (int k = 0; k < 2; k++) {
        const char *p = k == 0 ? name : (plus ? plus + 1 : NULL);
        if (p == NULL) break;
        size_t len = k == 0 && plus ? (size_t)(plus - name) : strlen(p);
        if (len >= sizeof(part)) len = sizeof(part) - 1;
        memcpy(part, p, len);
        part[len] = '\0';
        const char *label = part;
        for (size_t i = 0; i < sizeof(kLabels) / sizeof(kLabels[0]); i++)
            if (strcmp(part, kLabels[i].name) == 0) label = T(kLabels[i].label);
        size_t used = strlen(buf);
        snprintf(buf + used, n - used, "%s%s", k ? " + " : "", label);
    }
    return buf;
}

void BindButton(int action, int slot, float w) {
    int id = action * 4 + slot;
    const char *name = slot < 2 ? ui.edit.bind.key[action][slot] : ui.edit.bind.pad[action][slot - 2];
    char label[96], shown[64];
    if (ui.capture == id) {
        snprintf(label, sizeof(label), "%s##b%d", T(slot < 2 ? "Press a key..." : "Press a button..."), id);
    } else if (name[0] == '\0') {
        snprintf(label, sizeof(label), "-##b%d", id);
    } else {
        snprintf(label, sizeof(label), "%s##b%d", slot < 2 ? Frontend_KeyText(name) : PadLabel(name, shown, sizeof(shown)), id);
    }
    if (ui.capture == id) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
    if (ImGui::Button(label, ImVec2(w, 0)) && ui.capture < 0) {
        ui.capture = id;
        ui.captureStart = SDL_GetTicks();
    }
    ImGui::SetItemTooltip("%s", T("Click, then press a key or button. Right-click or Delete clears."));
    if (ui.capture == id) ImGui::PopStyleColor();
    /* right-click, Delete, or the pad's top face button: unbound */
    if (ui.capture < 0 && (ImGui::IsItemClicked(ImGuiMouseButton_Right) ||
                           (ImGui::IsItemFocused() && (ImGui::IsKeyPressed(ImGuiKey_Delete, false) ||
                                                       ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false))))) {
        char *slotName = slot < 2 ? ui.edit.bind.key[action][slot] : ui.edit.bind.pad[action][slot - 2];
        slotName[0] = '\0';
        Apply();
    }
}

/* the face buttons' layout: in General and in Controls, the same setting */
void LayoutCombo() {
    int layout = ui.edit.xboxButtons ? 1 : 0;
    const char *layouts[] = {"Nintendo", "Xbox / Dreamcast"};
    ImGui::SetNextItemWidth(Px() * 12);
    if (Combo("Button layout", &layout, layouts, 2)) {
        ui.edit.xboxButtons = layout ? TRUE : FALSE;
        Port_DefaultFaceBindings(&ui.edit.bind, ui.edit.xboxButtons);
        Apply();
    }
    if (ui.settingsFrom == SCREEN_PAUSE) ImGui::SetItemTooltip("%s", T("The game's X/Y labels change on the next start."));
}

void GeneralTab() {
    LayoutCombo();
    Check("Background gamepad input", &ui.edit.backgroundInput) && (Apply(), true);
    Check("Pause when in background", &ui.edit.pauseUnfocused) && (Apply(), true);
    Check("Show FPS", &ui.edit.showFps) && (Apply(), true);
    ImGui::SetItemTooltip("%s", T("Shows the frame rate while playing."));
    int ff = ui.edit.fastForwardToggle ? 1 : 0;
    const char *ffItems[] = {"Hold", "Toggle"};
    ImGui::SetNextItemWidth(Px() * 10);
    if (Combo("Fast forward", &ff, ffItems, 2)) {
        ui.edit.fastForwardToggle = ff ? TRUE : FALSE;
        Apply();
    }
}

void ControlsTab() {
    LayoutCombo();
    ImGui::SameLine();
    if (ImGui::Button(T("Reset keyboard"))) {
        PortBindings d;
        Port_DefaultBindings(&d, ui.edit.xboxButtons);
        memcpy(ui.edit.bind.key, d.key, sizeof(d.key));
        Apply();
    }
    ImGui::SameLine();
    if (ImGui::Button(T("Reset gamepad"))) {
        PortBindings d;
        Port_DefaultBindings(&d, ui.edit.xboxButtons);
        memcpy(ui.edit.bind.pad, d.pad, sizeof(d.pad));
        Apply();
    }
    if (ImGui::BeginTable("binds", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, Frontend_Language() == PORT_LANGUAGE_SPANISH ? 1.35f : 1.3f);
        ImGui::TableSetupColumn(T("Key"), ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn(T("Key 2"), ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn(T("Pad"), ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableSetupColumn(T("Pad 2"), ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableHeadersRow();
        for (int a = 0; a < PORT_ACT_COUNT; a++) {
            if (a == PORT_ACT_FIRST_HOTKEY) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextDisabled("%s", T("Hotkeys"));
            }
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(T(Port_ActionLabel((PortAction)a)));
            for (int s = 0; s < 4; s++) {
                ImGui::TableSetColumnIndex(s + 1);
                BindButton(a, s, -FLT_MIN);
            }
        }
        ImGui::EndTable();
    }
}

void GraphicsTab() {
    const float w = Px() * 10;
    BOOL hw = Platform_HasRenderer(PORT_RENDERER_HARDWARE);
    /* software, or what the hardware renderer draws with (PortConfig.api) */
    static const int kRendApi[] = {-1, 0,
#ifdef RH_VULKAN
                                   1,
#endif
#ifdef RH_D3D
                                   2,
#endif
    };
    static const char *const kRendName[] = {"Software", "OpenGL", "Vulkan", "Direct3D"};
    const int nRend = (int)(sizeof kRendApi / sizeof kRendApi[0]);
    const char *renderers[4];
    int r = 0;
    for (int i = 0; i < nRend; i++) {
        renderers[i] = kRendName[kRendApi[i] + 1];
        if (ui.edit.renderer == PORT_RENDERER_SOFTWARE ? kRendApi[i] < 0 : kRendApi[i] == ui.edit.api) r = i;
    }
    ImGui::SetNextItemWidth(w);
    if (Combo("Renderer", &r, renderers, nRend)) {
        ui.edit.renderer = kRendApi[r] < 0 ? PORT_RENDERER_SOFTWARE : PORT_RENDERER_HARDWARE;
        if (kRendApi[r] >= 0) ui.edit.api = kRendApi[r];
        Apply();
    }
    ImGui::SetItemTooltip("%s", T(hw ? "What draws the game's visuals." : "No graphics card renderer is available."));
    if (ui.edit.renderer != PORT_RENDERER_SOFTWARE && ui.screen != SCREEN_NONE && GlGpu_Api() >= 0 && GlGpu_Api() != ui.edit.api)
        ImGui::TextDisabled(T("In use: %s"), kRendName[GlGpu_Api() + 1]);

    static const CompositorLayout kModes[] = {COMPOSITOR_LAYOUT_TV, COMPOSITOR_LAYOUT_SIDE_BY_SIDE,
                                              COMPOSITOR_LAYOUT_STACKED, COMPOSITOR_LAYOUT_SINGLE};
    const char *modes[] = {"TV", "Side by side", "Stacked", "Single screen"};
    int m = 0;
    for (int i = 0; i < 4; i++)
        if (kModes[i] == ui.edit.layout) m = i;
    ImGui::SetNextItemWidth(w);
    if (Combo("Display mode", &m, modes, 4)) {
        ui.edit.layout = kModes[m];
        Apply();
    }
    if (ui.edit.layout == COMPOSITOR_LAYOUT_SINGLE) {
        int s = ui.edit.mainScreen == PORT_SCREEN_BOTTOM ? 1 : 0;
        const char *screens[] = {"Top", "Bottom"};
        ImGui::SetNextItemWidth(w);
        if (Combo("Main screen", &s, screens, 2)) {
            ui.edit.mainScreen = s ? PORT_SCREEN_BOTTOM : PORT_SCREEN_TOP;
            Apply();
        }
        Check("Show other screen", &ui.edit.overlayVisible) && (Apply(), true);
    }
    /* the tv screen's shape: the field, battles and world map wider, the menus 4:3 */
    {
        const bool tvMode = ui.edit.layout == COMPOSITOR_LAYOUT_TV;
        const char *aspects[] = {"4:3 (original)", "16:9", "21:9", "Auto"};
        int a = ui.edit.aspect == PORT_ASPECT_16_9 ? 1 : ui.edit.aspect == PORT_ASPECT_21_9 ? 2 : ui.edit.aspect == PORT_ASPECT_AUTO ? 3 : 0;
        if (!tvMode) ImGui::BeginDisabled();
        ImGui::SetNextItemWidth(w);
        if (Combo("Aspect ratio", &a, aspects, 4)) {
            ui.edit.aspect = a == 1 ? PORT_ASPECT_16_9 : a == 2 ? PORT_ASPECT_21_9 : a == 3 ? PORT_ASPECT_AUTO : PORT_ASPECT_4_3;
            Apply();
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_ForTooltip))
            ImGui::SetTooltip("%s", T(!tvMode ? "TV mode only." : "The shape of the picture."));
        if (!tvMode) ImGui::EndDisabled();

        /* where a wide screen's HUD goes: the middle 4:3, or the wide view's edges */
        const bool wide = tvMode && a != 0;
        const char *uis[] = {"Standard (4:3)", "Expanded"};
        int u = ui.edit.ui == PORT_UI_EXPANDED ? 1 : 0;
        if (!wide) ImGui::BeginDisabled();
        ImGui::SetNextItemWidth(w);
        if (Combo("UI", &u, uis, 2)) {
            ui.edit.ui = u ? PORT_UI_EXPANDED : PORT_UI_STANDARD;
            Apply();
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_ForTooltip))
            ImGui::SetTooltip("%s", T(!wide ? "Wide aspect ratios only."
                                      : u == 0 ? "The HUD stays in the middle." : "The HUD at the screen's edges."));
        if (!wide) ImGui::EndDisabled();
    }

    const char *res[] = {"Auto", "Original", "2x", "3x"};
    int rv = ui.edit.tvScale < 0 ? 0 : ui.edit.tvScale > 3 ? 3 : ui.edit.tvScale;
    ImGui::SetNextItemWidth(w);
    if (Combo("Resolution", &rv, res, 4)) {
        ui.edit.tvScale = ui.edit.internalScale = rv; /* both renderers' (0: auto) */
        Apply();
    }
    ImGui::SetItemTooltip("%s", T(ui.edit.renderer != PORT_RENDERER_HARDWARE ? "Software: TV mode only."
                                  : rv == 0 ? "Auto: the game's internal resolution follows the size of the window."
                                  : rv == 1 ? "Original: the game's original 240p resolution."
                                            : "The game's internal resolution."));
    const char *down[] = {"Off", "2x", "4x"};
    int dv = ui.edit.downsample >= 4 ? 2 : ui.edit.downsample >= 2 ? 1 : 0;
    ImGui::SetNextItemWidth(w);
    if (Combo("Downsampling", &dv, down, 3)) {
        ui.edit.downsample = dv == 2 ? 4 : dv == 1 ? 2 : 1;
        Apply();
    }
    ImGui::SetItemTooltip("%s", T(ui.edit.renderer == PORT_RENDERER_HARDWARE
                                      ? "Renders larger and scales down. Disabled when resolution is set to Auto."
                                      : "Software: TV mode only."));
    /* anti-aliasing: the hardware renderer's alone (greyed out with the software one) */
    const bool sw = ui.edit.renderer == PORT_RENDERER_SOFTWARE;
    if (sw) ImGui::BeginDisabled();
    const char *msaa[] = {"Off", "2x", "4x", "8x"};
    int av = ui.edit.msaa >= 8 ? 3 : ui.edit.msaa >= 4 ? 2 : ui.edit.msaa >= 2 ? 1 : 0;
    ImGui::SetNextItemWidth(w);
    if (Combo("MSAA", &av, msaa, 4)) {
        ui.edit.msaa = av == 3 ? 8 : av == 2 ? 4 : av == 1 ? 2 : 0;
        Apply();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_ForTooltip))
        ImGui::SetTooltip("%s", T(sw ? "Hardware renderer only." : "Smooths 3D edges."));
    Check("FXAA", &ui.edit.fxaa) && (Apply(), true);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_ForTooltip))
        ImGui::SetTooltip("%s", T(sw ? "Hardware renderer only." : "Smooths the whole 3D picture."));
    /* fsr: the 3D rendered smaller and scaled up with AMD FSR */
    const char *fsr[] = {"Off", "Quality", "Performance"};
    int fsrV = ui.edit.fsr < 0 ? 0 : ui.edit.fsr > 2 ? 2 : ui.edit.fsr;
    ImGui::SetNextItemWidth(w);
    if (Combo("FSR", &fsrV, fsr, 3)) {
        ui.edit.fsr = fsrV;
        Apply();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_ForTooltip))
        ImGui::SetTooltip("%s", T(sw ? "Hardware renderer only." : "Renders the 3D smaller and scales it up."));
    const char *fsrVer[] = {"Auto", "FSR 1"};
    int fsrVerV = ui.edit.fsrVersion ? 1 : 0;
    if (ui.edit.fsr == 0) ImGui::BeginDisabled();
    ImGui::SetNextItemWidth(w);
    if (Combo("FSR version", &fsrVerV, fsrVer, 2)) {
        ui.edit.fsrVersion = fsrVerV;
        Apply();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_ForTooltip))
        ImGui::SetTooltip("%s", T("Auto uses the newest FSR available."));
    if (ui.edit.fsr == 0) ImGui::EndDisabled();
    if (!sw && GlGpu_Upscaler()[0] != '\0') ImGui::TextDisabled(T("In use: AMD %s"), GlGpu_Upscaler());
    /* frame_rate: the 3D interpolated between the game's frames (0: the game's own) */
    const char *rates[] = {"Original", "60", "120", "144", "165", "240", "Display"};
    static const int rateVal[] = {0, 60, 120, 144, 165, 240, PORT_FRAMERATE_DISPLAY};
    int qv = 0;
    for (int i = 1; i < 7; i++)
        if (ui.edit.frameRate == rateVal[i] ||
            (ui.edit.frameRate > 0 && rateVal[i] > 0 && ui.edit.frameRate >= rateVal[i]))
            qv = i;
    if (ui.edit.frameRate == PORT_FRAMERATE_DISPLAY) qv = 6;
    ImGui::SetNextItemWidth(w);
    if (Combo("Frame rate", &qv, rates, 7)) {
        ui.edit.frameRate = rateVal[qv];
        Apply();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_ForTooltip))
        ImGui::SetTooltip("%s", T(sw ? "Hardware renderer only." : "Sets the game's frame rate."));
    if (sw) ImGui::EndDisabled();
    /* the picture's scaling to the window: whole multiples (sharp), any size sharp, or any size
     * smoothed (integer_scale and linear in the settings) */
    const char *scaling[] = {"Integer", "Point", "Bilinear"};
    int sv = ui.edit.integerScale ? 0 : ui.edit.linearFilter ? 2 : 1;
    ImGui::SetNextItemWidth(w);
    if (Combo("Screen scaling", &sv, scaling, 3)) {
        ui.edit.integerScale = sv == 0;
        ui.edit.linearFilter = sv == 2;
        Apply();
    }
    ImGui::SetItemTooltip("%s", T("How the picture is scaled to the window."));
    const char *filt[] = {"Off", "3D textures only (recommended)", "Everything"};
    int fv = ui.edit.textureFilter < 0 ? 0 : ui.edit.textureFilter > 2 ? 2 : ui.edit.textureFilter;
    /* wide enough for its longest option */
    float fw = ImGui::CalcTextSize(T(filt[1])).x + ImGui::GetFrameHeight() + ImGui::GetStyle().FramePadding.x * 2.0f;
    ImGui::SetNextItemWidth(fw > w ? fw : w);
    if (Combo("Bilinear filtering", &fv, filt, 3)) {
        ui.edit.textureFilter = fv;
        Apply();
    }
    ImGui::SetItemTooltip("%s", T("Smooths 3D textures."));
    Check("DS vertex rounding", &ui.edit.dsRounding) && (Apply(), true);
    ImGui::SetItemTooltip("%s", T("3D wobbles as on the DS."));
    Check("Vsync", &ui.edit.vsync) && (Apply(), true);
    Check("Fullscreen", &ui.edit.fullscreen) && (Apply(), true);
}

void SoundTab() {
    ImGui::SetNextItemWidth(Px() * 14);
    if (ImGui::SliderInt(T("Volume"), &ui.edit.volume, 0, 100, "%d%%")) Apply();
    ImGui::SetNextItemWidth(Px() * 14);
    if (ImGui::SliderInt(T("Music"), &ui.edit.musicVolume, 0, 100, "%d%%")) Apply();
    ImGui::SetNextItemWidth(Px() * 14);
    if (ImGui::SliderInt(T("Sound effects"), &ui.edit.sfxVolume, 0, 100, "%d%%")) Apply();
}

void SettingsScreen() {
    if (ui.settingsFrom == SCREEN_LAUNCHER) {
        FullWindow("##launcherbg");
        ImGui::End();
    }
    ImGuiViewport *vp = ImGui::GetMainViewport();
    float s = (float)ui.scale;
    ImVec2 size(560.0f * s, 400.0f * s);
    if (size.x > vp->WorkSize.x - 16.0f) size.x = vp->WorkSize.x - 16.0f;
    if (size.y > vp->WorkSize.y - 16.0f) size.y = vp->WorkSize.y - 16.0f;
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(size);
    ImGui::Begin(T("Settings"), NULL, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse |
                                       ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                                       ImGuiWindowFlags_NoScrollWithMouse);
    if (ui.capture < 0 && (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_PageUp, false)))
        ui.tabRequest = (ui.tab + TAB_COUNT - 1) % TAB_COUNT;
    if (ui.capture < 0 && (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_PageDown, false)))
        ui.tabRequest = (ui.tab + 1) % TAB_COUNT;
    static const char *const kTabs[TAB_COUNT] = {"General", "Controls", "Graphics", "Sound"};
    float footer = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y * 2.0f + 2.0f;
    if (ImGui::BeginTabBar("tabs")) {
        for (int t = 0; t < TAB_COUNT; t++) {
            ImGuiTabItemFlags f = ui.tabRequest == t ? ImGuiTabItemFlags_SetSelected : 0;
            if (ImGui::BeginTabItem(T(kTabs[t]), NULL, f)) {
                ui.tab = t;
                ImGui::BeginChild("page", ImVec2(0, -footer), ImGuiChildFlags_NavFlattened);
                if (ui.focusFirst) {
                    ImGui::SetKeyboardFocusHere();
                    ui.focusFirst = false;
                }
                switch (t) {
                case TAB_GENERAL: GeneralTab(); break;
                case TAB_CONTROLS: ControlsTab(); break;
                case TAB_GRAPHICS: GraphicsTab(); break;
                default: SoundTab(); break;
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
        }
        ImGui::EndTabBar();
    }
    if (ui.tabRequest >= 0) {
        ui.tabRequest = -1;
        ui.focusFirst = true;
    }
    ImGui::Separator();
    float bw = BtnW(6, T("Close"));
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bw);
    bool back = ImGui::Button(T("Close"), ImVec2(bw, 0));
    if (ui.capture < 0 && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup) && !ImGui::IsAnyItemActive() &&
        (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)))
        back = true;
    ImGui::End();
    if (back) {
        Save();
        ui.screen = ui.settingsFrom;
        ui.focusFirst = true;
    }
}

/* ---- Notices ---- */

/* A notice: a line or two at the top left for a moment, with a small picture for a screenshot or
 * save state. The picture's pixels arrive while the frame is drawn (PictureHook), so the texture
 * is made when the notice is next drawn. */
const Uint32 kNoticeMs = 2500, kNoticePicMs = 3500;
char gNotice[200];
Uint32 gNoticeAt;
struct NoticePic {
    unsigned char *rgba; /* kept until a texture is made of it */
    int w, h;
    Uint64 tex, raw;
    bool want;           /* the notice up waits for a save state's picture */
} gNoticePic;

Uint32 NoticeLife() { return gNoticePic.tex != 0 || gNoticePic.rgba != NULL ? kNoticePicMs : kNoticeMs; }
bool NoticeUp() { return gNotice[0] != '\0' && SDL_GetTicks() - gNoticeAt < NoticeLife(); }

Uint64 UiTexCreate(const void *rgba, int w, int h, Uint64 *raw);
void UiTexDestroy(Uint64 tex, Uint64 raw);

void NoticePicDrop() {
    if (gNoticePic.tex != 0 || gNoticePic.raw != 0) UiTexDestroy(gNoticePic.tex, gNoticePic.raw);
    free(gNoticePic.rgba);
    memset(&gNoticePic, 0, sizeof gNoticePic);
}

/* The picture (3 bytes a pixel, blue first) made small for the notice up: each pixel the
 * average of the block of the picture it covers */
void NoticePicSet(const unsigned char *bgr, int pitch, int w, int h) {
    const int maxW = 192, maxH = 108;
    int tw = w, th = h;
    bool want = gNoticePic.want;
    NoticePicDrop();
    gNoticePic.want = want;
    if (w <= 0 || h <= 0) return;
    if (tw > maxW) th = (int)((long long)th * maxW / tw), tw = maxW;
    if (th > maxH) tw = (int)((long long)tw * maxH / th), th = maxH;
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;
    unsigned char *o = (unsigned char *)malloc((size_t)tw * (size_t)th * 4);
    if (o == NULL) return;
    for (int y = 0; y < th; y++) {
        int y0 = (int)((long long)y * h / th), y1 = (int)((long long)(y + 1) * h / th);
        if (y1 <= y0) y1 = y0 + 1;
        for (int x = 0; x < tw; x++) {
            int x0 = (int)((long long)x * w / tw), x1 = (int)((long long)(x + 1) * w / tw);
            unsigned sum[3] = {0, 0, 0}, n = 0;
            if (x1 <= x0) x1 = x0 + 1;
            for (int sy = y0; sy < y1; sy++) {
                const unsigned char *p = bgr + (size_t)sy * (size_t)pitch + (size_t)x0 * 3;
                for (int sx = x0; sx < x1; sx++, p += 3, n++) sum[0] += p[0], sum[1] += p[1], sum[2] += p[2];
            }
            unsigned char *d = o + ((size_t)y * (size_t)tw + (size_t)x) * 4;
            d[0] = (unsigned char)((sum[2] + n / 2) / n);
            d[1] = (unsigned char)((sum[1] + n / 2) / n);
            d[2] = (unsigned char)((sum[0] + n / 2) / n);
            d[3] = 255;
        }
    }
    gNoticePic.rgba = o;
    gNoticePic.w = tw;
    gNoticePic.h = th;
}

void DrawNotice() {
    if (!NoticeUp()) {
        if (gNoticePic.tex != 0 || gNoticePic.rgba != NULL) NoticePicDrop();
        return;
    }
    Uint32 age = SDL_GetTicks() - gNoticeAt, life = NoticeLife();
    float a = age + 400 > life ? (float)(life - age) / 400.0f : 1.0f;
    ImGuiViewport *vp = ImGui::GetMainViewport();
    float k = (float)(ui.scale > 0 ? ui.scale : 1), m = 8.0f * k;
    if (gNoticePic.rgba != NULL && gNoticePic.tex == 0) {
        gNoticePic.tex = UiTexCreate(gNoticePic.rgba, gNoticePic.w, gNoticePic.h, &gNoticePic.raw);
        free(gNoticePic.rgba);
        gNoticePic.rgba = NULL;
    }
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + m, vp->WorkPos.y + m));
    ImGui::SetNextWindowBgAlpha(0.8f);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, a);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 4.0f * k);
    ImGui::Begin("##notice", NULL,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoMove);
    if (gNoticePic.tex != 0) {
        /* the picture at half its size in a small window, whole in a tall one */
        float pw = (float)gNoticePic.w * k * 0.5f, ph = (float)gNoticePic.h * k * 0.5f;
        ImGui::Image((ImTextureID)gNoticePic.tex, ImVec2(pw, ph));
        ImGui::SameLine();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (ph - ImGui::CalcTextSize(gNotice).y) * 0.5f);
    }
    ImGui::TextUnformatted(gNotice);
    ImGui::End();
    ImGui::PopStyleVar(2);
}

/* The presenter saved a picture (sdl_platform.h): a screenshot in the screenshots' folder is
 * told of with it, and a save state's is shown with the notice of the save */
void PictureHook(const char *path, BOOL thumb, const u8 *bgr, int pitch, int w, int h) {
    if (thumb) {
        if (!gNoticePic.want || !NoticeUp()) return;
        NoticePicSet(bgr, pitch, w, h);
        gNoticePic.want = false;
        return;
    }
    const char *dir = Frontend_ScreenshotDir();
    size_t n = dir != NULL ? strlen(dir) : 0;
    if (n == 0 || strncmp(path, dir, n) != 0) return; /* a test's, the menus' own */
    const char *name = path + n;
    while (*name == '/' || *name == '\\') name++;
    Frontend_Notice("Screenshot saved\n%s", name);
    NoticePicSet(bgr, pitch, w, h);
}

/* ---- The frame counter ---- */

/* The pictures shown in the last half second, as so many a second (show_fps): counted where
 * each is drawn, so the frames a frame rate setting puts in between count too */
struct {
    Uint64 t0;
    int n;
    float fps, ms;
} gFps;

void FpsCount() {
    Uint64 now = SDL_GetPerformanceCounter(), f = SDL_GetPerformanceFrequency();
    if (gFps.t0 == 0) gFps.t0 = now;
    gFps.n++;
    if (now - gFps.t0 >= f / 2) {
        double s = (double)(now - gFps.t0) / (double)f;
        gFps.fps = (float)(gFps.n / s);
        gFps.ms = (float)(s * 1000.0 / gFps.n);
        gFps.n = 0;
        gFps.t0 = now;
    }
}

bool FpsShown() { return Port_GetConfig()->showFps && ui.screen == SCREEN_NONE; }

void DrawFps() {
    if (!FpsShown() || gFps.fps <= 0.0f) return;
    ImGuiViewport *vp = ImGui::GetMainViewport();
    float m = 8.0f * (float)(ui.scale > 0 ? ui.scale : 1);
    char text[48];
    snprintf(text, sizeof(text), "%.0f fps  %.1f ms", gFps.fps, gFps.ms);
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x - m, vp->WorkPos.y + m), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.55f);
    ImGui::Begin("##fps", NULL,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoMove);
    ImGui::TextUnformatted(text);
    ImGui::End();
}

/* ---- Save states ---- */

FrontendStateSaveFn gSaveHook;
FrontendStateLoadFn gLoadHook;

enum { CONFIRM_NONE, CONFIRM_OVERWRITE, CONFIRM_DELETE };

/* A save state's picture as a texture, loaded when first drawn and again when its file changes
 * (or a save asked for it: Frontend_StateSaved). Let go of when the menu closes. */
struct Thumb {
    char path[1200]; /* the .png, or a build before's .bmp */
    Uint64 tex;
    int w, h;
    long long time, size;
    int reloadAt; /* ui.frames: loaded again then (0 none) */
    Uint64 raw;   /* the presenter's texture behind tex (UiTexCreate) */
};
const int kThumbs = 160;
Thumb gThumbs[kThumbs];
int gThumbCount;

/* A picture for ImGui to draw: the presenter's texture, or with Vulkan a descriptor set of
 * its image (*raw: what the presenter gave, to let go) */
Uint64 UiTexCreate(const void *rgba, int w, int h, Uint64 *raw) {
    *raw = PlatformSdl_CreateUiTexture(rgba, w, h);
#ifdef RH_VULKAN
    if (*raw != 0 && ui.backend == BACKEND_VK) {
        VkImg *im = (VkImg *)(uintptr_t)*raw;
        return (Uint64)(uintptr_t)ImGui_ImplVulkan_AddTexture(gVk.linear, im->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
#endif
#ifdef RH_D3D
    if (*raw != 0 && ui.backend == BACKEND_DX) return (Uint64)(uintptr_t)((VkImg *)(uintptr_t)*raw)->view; /* its view */
#endif
    return *raw;
}

void UiTexDestroy(Uint64 tex, Uint64 raw) {
#ifdef RH_VULKAN
    if (tex != 0 && ui.backend == BACKEND_VK) {
        Vk_Flush(TRUE);
        ImGui_ImplVulkan_RemoveTexture((VkDescriptorSet)(uintptr_t)tex);
    }
#endif
    PlatformSdl_DestroyUiTexture(raw);
}

void ReleaseThumbs() {
    NoticePicDrop(); /* the presenter's too */
    for (int i = 0; i < gThumbCount; i++) UiTexDestroy(gThumbs[i].tex, gThumbs[i].raw);
    gThumbCount = 0;
}

void FileStat(const char *path, long long *time, long long *size) {
    struct stat st;
    *time = *size = -1;
    if (stat(path, &st) != 0) return;
    *time = (long long)st.st_mtime;
    *size = (long long)st.st_size;
}

void LoadThumb(Thumb *t) {
    UiTexDestroy(t->tex, t->raw);
    t->tex = t->raw = 0;
    t->w = t->h = 0;
    FileStat(t->path, &t->time, &t->size);
    if (t->size <= 0) return;
    size_t n = strlen(t->path);
    if (n > 4 && SDL_strcasecmp(t->path + n - 4, ".png") == 0) {
        int w = 0, h = 0;
        u8 *px = Png_Read(t->path, &w, &h);
        if (px == NULL) return;
        t->tex = UiTexCreate(px, w, h, &t->raw);
        if (t->tex != 0) t->w = w, t->h = h;
        Png_Free(px);
        return;
    }
    SDL_Surface *s = SDL_LoadBMP(t->path);
    if (s == NULL) return;
    SDL_Surface *c = SDL_ConvertSurfaceFormat(s, SDL_PIXELFORMAT_ABGR8888, 0); /* RGBA bytes */
    SDL_FreeSurface(s);
    if (c == NULL) return;
    if (c->pitch == c->w * 4) {
        t->tex = UiTexCreate(c->pixels, c->w, c->h, &t->raw);
        if (t->tex != 0) t->w = c->w, t->h = c->h;
    }
    SDL_FreeSurface(c);
}

Thumb *FindThumb(const char *bmp, bool add) {
    for (int i = 0; i < gThumbCount; i++)
        if (strcmp(gThumbs[i].path, bmp) == 0) return &gThumbs[i];
    if (!add) return NULL;
    if (gThumbCount == kThumbs) ReleaseThumbs();
    Thumb *t = &gThumbs[gThumbCount++];
    memset(t, 0, sizeof(*t));
    snprintf(t->path, sizeof(t->path), "%s", bmp);
    LoadThumb(t);
    return t;
}

Thumb *GetThumb(const char *statePath) {
    char bmp[1200];
    Frontend_ThumbPath(statePath, bmp, sizeof(bmp));
    if (Frontend_FileTime(bmp) == 0) { /* a state of a build before: its picture a .bmp */
        char old[1200];
        size_t n = strlen(bmp);
        snprintf(old, sizeof(old), "%s", bmp);
        if (n > 4) memcpy(old + n - 4, ".bmp", 4);
        if (Frontend_FileTime(old) != 0) memcpy(bmp, old, sizeof(bmp));
    }
    Thumb *t = FindThumb(bmp, true);
    long long time, size;
    FileStat(bmp, &time, &size);
    if (time != t->time || size != t->size || (t->reloadAt != 0 && ui.frames >= t->reloadAt)) {
        t->reloadAt = 0;
        LoadThumb(t);
    }
    return t;
}

/* The picture fitted in a w x h box (a dark box with a word when there is none) */
void DrawThumb(const char *statePath, bool exists, float w, float h) {
    Thumb *t = exists ? GetThumb(statePath) : NULL;
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), ImGui::GetColorU32(ImGuiCol_FrameBg));
    if (t != NULL && t->tex != 0) {
        float sw = w, sh = w * (float)t->h / (float)t->w;
        if (sh > h) sh = h, sw = h * (float)t->w / (float)t->h;
        ImVec2 a(p.x + (w - sw) * 0.5f, p.y + (h - sh) * 0.5f);
        dl->AddImage((ImTextureID)t->tex, a, ImVec2(a.x + sw, a.y + sh));
    } else {
        const char *word = T(exists ? "No picture" : "Empty");
        ImVec2 ts = ImGui::CalcTextSize(word);
        dl->AddText(ImVec2(p.x + (w - ts.x) * 0.5f, p.y + (h - ts.y) * 0.5f), ImGui::GetColorU32(ImGuiCol_TextDisabled),
                    word);
    }
    ImGui::Dummy(ImVec2(w, h));
}

void FormatTime(long long t, char *buf, size_t n) {
    time_t tt = (time_t)t;
    struct tm *lt = localtime(&tt);
    if (t <= 0 || lt == NULL || strftime(buf, n, "%Y-%m-%d  %H:%M:%S", lt) == 0) snprintf(buf, n, "-");
}

/* "Slot 3", "Autosave" or the file's name */
void StateLabel(const char *path, char *buf, size_t n) {
    char slot[1100];
    for (int i = 1; i <= PORT_STATE_SLOTS; i++)
        if (Frontend_SlotPath(i, slot, sizeof(slot)) && strcmp(slot, path) == 0) {
            snprintf(buf, n, T("Slot %d"), i);
            return;
        }
    const char *name = path + strlen(path);
    while (name > path && name[-1] != '/' && name[-1] != '\\') name--;
    snprintf(buf, n, "%s", strncmp(name, "auto_", 5) == 0 ? T("Autosave") : name);
}

void SaveTo(const char *path) {
    char label[64];
    StateLabel(path, label, sizeof(label));
    int r = gSaveHook != NULL ? gSaveHook(path) : 0;
    if (r < 0) Frontend_Notice("%s: saved when the game goes on", label);
}

void LoadFrom(const char *path) {
    if (gLoadHook == NULL) return;
    gLoadHook(path);
    ui.pauseDone = true; /* loaded at the end of the frame the game goes on with */
    ui.pauseResult = FRONTEND_RESUME;
}

void Ask(int what, const char *path, const char *label) {
    ui.confirm = what;
    ui.openConfirm = true;
    snprintf(ui.confirmPath, sizeof(ui.confirmPath), "%s", path);
    snprintf(ui.confirmLabel, sizeof(ui.confirmLabel), "%s", label);
}

void ConfirmPopup() {
    if (ui.openConfirm) {
        ImGui::OpenPopup(T("Confirm"));
        ui.openConfirm = false;
    }
    ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal(T("Confirm"), NULL,
                               ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize)) {
        const char *other = Frontend_OtherRom(ui.confirmPath);
        if (ui.confirm == CONFIRM_OVERWRITE && other != NULL)
            ImGui::Text(T("Save over %s? It is the %s ROM's."), ui.confirmLabel, T(other));
        else if (ui.confirm == CONFIRM_OVERWRITE) ImGui::Text(T("Save over %s?"), ui.confirmLabel);
        else ImGui::Text(T("Delete %s? It cannot be brought back."), ui.confirmLabel);
        ImGui::Spacing();
        float bw = Px() * 6;
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        if (ImGui::Button(T("No"), ImVec2(bw, 0)) ||
            (!ImGui::IsWindowAppearing() && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                                             ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)))) {
            ui.confirm = CONFIRM_NONE;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(T(ui.confirm == CONFIRM_OVERWRITE ? "Save" : "Delete"), ImVec2(bw, 0))) {
            if (ui.confirm == CONFIRM_OVERWRITE) {
                SaveTo(ui.confirmPath);
            } else {
                Frontend_DeleteState(ui.confirmPath);
                Frontend_Notice("Deleted %s", ui.confirmLabel);
                ui.autosDirty = true;
            }
            ui.confirm = CONFIRM_NONE;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

float ThumbH() { return 72.0f * (float)ui.scale; }

/* The rows' buttons, all as wide as the widest */
float StateBtnW() {
    static const char *const kTexts[] = {"Save", "Load", "Quick slot", "Delete"};
    float w = 0;
    for (const char *t : kTexts) {
        float b = BtnW(6, T(t));
        if (b > w) w = b;
    }
    return w;
}

/* One row: the picture, what it is, its buttons (canSave: a slot) */
void StateRow(int id, const char *path, const char *title, bool canSave, bool quick, int slot) {
    long long t = Frontend_FileTime(path);
    bool exists = t != 0;
    const char *other = exists ? Frontend_OtherRom(path) : NULL;
    float th = ThumbH(), tw = th * 16.0f / 9.0f;
    char when[64], label[64];
    StateLabel(path, label, sizeof(label));
    if (exists) FormatTime(t, when, sizeof(when));
    ImGui::PushID(id);
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    DrawThumb(path, exists, tw, th);
    ImGui::TableSetColumnIndex(1);
    ImGui::TextUnformatted(title);
    if (quick) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", T("(quick slot)"));
    }
    if (exists) ImGui::TextDisabled("%s", when);
    else ImGui::TextDisabled("%s", T("Empty"));
    if (other != NULL) ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.25f, 1.0f), T("%s ROM only"), T(other));
    ImGui::TableSetColumnIndex(2);
    float bw = StateBtnW();
    if (canSave) {
        if (ImGui::Button(T("Save"), ImVec2(bw, 0))) {
            if (exists) Ask(CONFIRM_OVERWRITE, path, label);
            else SaveTo(path);
        }
        ImGui::SameLine();
    }
    if (!exists || other != NULL) ImGui::BeginDisabled();
    if (ImGui::Button(T("Load"), ImVec2(bw, 0))) LoadFrom(path);
    if (!exists || other != NULL) ImGui::EndDisabled();
    if (other != NULL && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip(T("Made with the %s ROM. Start the game with that ROM to load it."), T(other));
    if (canSave) {
        if (quick) ImGui::BeginDisabled();
        if (ImGui::Button(T("Quick slot"), ImVec2(bw, 0))) {
            ui.edit.stateSlot = slot;
            Apply();
        }
        ImGui::SetItemTooltip("%s", T("F5 and F7 save and load this slot."));
        if (quick) ImGui::EndDisabled();
        ImGui::SameLine();
    }
    if (!exists) ImGui::BeginDisabled();
    if (ImGui::Button(T("Delete"), ImVec2(bw, 0))) Ask(CONFIRM_DELETE, path, label);
    if (!exists) ImGui::EndDisabled();
    ImGui::PopID();
}

bool BeginStateTable() {
    float th = ThumbH();
    if (!ImGui::BeginTable("states", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_PadOuterX))
        return false;
    ImGui::TableSetupColumn("pic", ImGuiTableColumnFlags_WidthFixed, th * 16.0f / 9.0f);
    ImGui::TableSetupColumn("what", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("do", ImGuiTableColumnFlags_WidthFixed, StateBtnW() * 2 + ImGui::GetStyle().ItemSpacing.x);
    return true;
}

/* A hotkey's first key, for the help line */
const char *KeyName(int action) {
    const char *k = ui.edit.bind.key[action][0][0] ? ui.edit.bind.key[action][0] : ui.edit.bind.key[action][1];
    return k[0] ? Frontend_KeyText(k) : T("(none)");
}

void SlotsTab() {
    ImGui::TextDisabled(T("%s saves the quick slot and %s loads it; %s and %s change it."), KeyName(PORT_ACT_SAVE_STATE),
                        KeyName(PORT_ACT_LOAD_STATE), KeyName(PORT_ACT_PREV_SLOT), KeyName(PORT_ACT_NEXT_SLOT));
    if (!BeginStateTable()) return;
    for (int s = 1; s <= PORT_STATE_SLOTS; s++) {
        char path[1100], title[32];
        if (!Frontend_SlotPath(s, path, sizeof(path))) continue;
        snprintf(title, sizeof(title), T("Slot %d"), s);
        StateRow(s, path, title, true, s == ui.edit.stateSlot, s);
    }
    ImGui::EndTable();
}

FrontendAutosave gAutos[PORT_AUTOSAVE_MAX * 3 + 16]; /* each ROM has its own */

void AutosavesTab() {
    Check("Autosave at the start of each battle and in each new area", &ui.edit.autosave) && (Apply(), true);
    ImGui::SetNextItemWidth(Px() * 14);
    if (ImGui::SliderInt(T("Autosaves kept"), &ui.edit.autosaveMax, 1, PORT_AUTOSAVE_MAX)) {
        if (ui.edit.autosaveMax < 1) ui.edit.autosaveMax = 1;
        if (ui.edit.autosaveMax > PORT_AUTOSAVE_MAX) ui.edit.autosaveMax = PORT_AUTOSAVE_MAX;
        Apply();
    }
    ImGui::SetItemTooltip("%s", T("Older autosaves are deleted past this many. Those of another ROM are not counted."));
    if (ui.autosDirty) {
        ui.autoCount = Frontend_ListAutosaves(gAutos, (int)(sizeof(gAutos) / sizeof(gAutos[0])));
        ui.autosDirty = false;
    }
    if (ui.autoCount == 0) {
        ImGui::Spacing();
        ImGui::TextDisabled("%s", T("No autosaves yet."));
        return;
    }
    if (!BeginStateTable()) return;
    for (int i = 0; i < ui.autoCount; i++) {
        char title[96];
        bool battle = gAutos[i].reason == FRONTEND_AUTO_BATTLE;
        if (gAutos[i].area[0] != 0) snprintf(title, sizeof(title), T(battle ? "Battle: %s" : "Entered: %s"), gAutos[i].area);
        else snprintf(title, sizeof(title), "%s", T(battle ? "Battle" : "New area"));
        StateRow(1000 + (int)gAutos[i].seq, gAutos[i].path, title, false, false, 0);
    }
    ImGui::EndTable();
}

void StatesScreen() {
    ImGuiViewport *vp = ImGui::GetMainViewport();
    float s = (float)ui.scale;
    ImVec2 size(620.0f * s, 460.0f * s);
    if (size.x > vp->WorkSize.x - 16.0f) size.x = vp->WorkSize.x - 16.0f;
    if (size.y > vp->WorkSize.y - 16.0f) size.y = vp->WorkSize.y - 16.0f;
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(size);
    ImGui::Begin(T("Save states"), NULL, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse |
                                          ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                                          ImGuiWindowFlags_NoScrollWithMouse);
    bool popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
    if (!popup && (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_PageUp, false) ||
                   ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_PageDown, false)))
        ui.statesTabRequest = 1 - ui.statesTab;
    float footer = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y * 2.0f + 2.0f;
    if (ImGui::BeginTabBar("statetabs")) {
        static const char *const kTabs[2] = {"Slots", "Autosaves"};
        for (int t = 0; t < 2; t++) {
            ImGuiTabItemFlags f = ui.statesTabRequest == t ? ImGuiTabItemFlags_SetSelected : 0;
            if (ImGui::BeginTabItem(T(kTabs[t]), NULL, f)) {
                if (ui.statesTab != t) ui.autosDirty = true;
                ui.statesTab = t;
                ImGui::BeginChild("page", ImVec2(0, -footer), ImGuiChildFlags_NavFlattened);
                if (ui.focusFirst) {
                    ImGui::SetKeyboardFocusHere();
                    ui.focusFirst = false;
                }
                if (t == 0) SlotsTab();
                else AutosavesTab();
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
        }
        ImGui::EndTabBar();
    }
    if (ui.statesTabRequest >= 0) {
        ui.statesTabRequest = -1;
        ui.focusFirst = true;
    }
    ConfirmPopup();
    ImGui::Separator();
    float bw = BtnW(6, T("Close"));
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bw);
    bool back = ImGui::Button(T("Close"), ImVec2(bw, 0));
    if (!popup && !ImGui::IsAnyItemActive() &&
        (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)))
        back = true;
    ImGui::End();
    if (back) {
        Save();
        ui.screen = SCREEN_PAUSE;
        ui.focusFirst = true;
    }
}

void OpenStates() {
    ui.screen = SCREEN_STATES;
    ui.focusFirst = true;
    ui.autosDirty = true;
    ui.confirm = CONFIRM_NONE;
    ui.statesTabRequest = ui.statesTab;
}

/* ---- Pause ---- */

void PauseScreen() {
    ImGuiViewport *vp = ImGui::GetMainViewport();
    float w = BtnW(10, T("Save states"));
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::Begin(T("Paused"), NULL, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse |
                                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings);
    if (ui.focusFirst) {
        ImGui::SetKeyboardFocusHere();
        ui.focusFirst = false;
    }
    if (ImGui::Button(T("Resume"), ImVec2(w, 0))) ui.pauseDone = true, ui.pauseResult = FRONTEND_RESUME;
    if (gSaveHook == NULL) ImGui::BeginDisabled();
    if (ImGui::Button(T("Save states"), ImVec2(w, 0))) OpenStates();
    if (gSaveHook == NULL) ImGui::EndDisabled();
    if (ImGui::Button(T("Settings"), ImVec2(w, 0))) {
        ui.settingsFrom = SCREEN_PAUSE;
        ui.screen = SCREEN_SETTINGS;
        ui.focusFirst = true;
    }
    if (ImGui::Button(T("Quit to launcher"), ImVec2(w, 0))) ui.pauseDone = true, ui.pauseResult = FRONTEND_QUIT_TO_LAUNCHER;
    if (ImGui::Button(T("Exit game"), ImVec2(w, 0))) ui.pauseDone = true, ui.pauseResult = FRONTEND_EXIT;
    if (ui.frames > 1 && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)))
        ui.pauseDone = true, ui.pauseResult = FRONTEND_RESUME;
    ImGui::End();
}

/* ---- Frames ---- */

void DrawHook() {
    FpsCount();
    if (ui.screen == SCREEN_NONE && !NoticeUp() && !FpsShown()) {
        if (gNoticePic.tex != 0 || gNoticePic.rgba != NULL) NoticePicDrop();
        return;
    }
    ImGuiIO &io = ImGui::GetIO();
    if (!EnsureBackend()) return;
    UpdateFonts();
    /* the pad's buttons while one is being bound, and after until they are let go, are not the menu's */
    if (ui.waitPadRelease && !AnyPadHeld()) ui.waitPadRelease = false;
    if (ui.capture >= 0 && ui.capture % 4 >= 2 && SDL_GetTicks() - ui.captureStart > 8000) ui.capture = -1;
    bool padNav = !ui.waitPadRelease && !(ui.capture >= 0 && ui.capture % 4 >= 2);
    if (padNav) io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    else io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
    /* Nintendo layout: the right face button confirms, the bottom one goes back */
    io.ConfigNavSwapGamepadButtons = !ui.edit.xboxButtons;

    if (ui.backend == BACKEND_GL) ImGui_ImplOpenGL3_NewFrame();
#ifdef RH_D3D
    else if (ui.backend == BACKEND_DX) ImGui_ImplDX11_NewFrame();
#endif
#ifdef RH_VULKAN
    else if (ui.backend == BACKEND_VK) ImGui_ImplVulkan_NewFrame();
#endif
    else ImGui_ImplSDLRenderer2_NewFrame();
    ImGui_ImplSDL2_NewFrame();
    ImGui::NewFrame();
    if (ImGui::IsKeyPressed(ImGuiKey_F11, false) && ui.capture < 0) {
        ui.edit.fullscreen = !ui.edit.fullscreen;
        Apply();
        Save();
    }
    switch (ui.screen) {
    case SCREEN_LAUNCHER: LauncherScreen(); break;
    case SCREEN_SETTINGS: SettingsScreen(); break;
    case SCREEN_PAUSE: PauseScreen(); break;
    case SCREEN_STATES: StatesScreen(); break;
    default: break;
    }
    DrawNotice();
    DrawFps();
    ImGui::Render();
    if (ui.backend == BACKEND_GL) ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
#ifdef RH_D3D
    else if (ui.backend == BACKEND_DX) ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
#endif
#ifdef RH_VULKAN
    else if (ui.backend == BACKEND_VK) ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), Vk_Cmd());
#endif
    else ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), PlatformSdl_Renderer());
    ui.frames++;

    if (ui.shotPath != NULL && ui.frames == ui.shotFrame) PlatformSdl_RequestUiScreenshot(ui.shotPath);
}

/* RH_KEY_AT=FRAME:Name,FRAME:Name,... (tests): a key pressed while the game runs, at that
 * frame of it, and let go 3 frames on. Names are SDL's scancode names ("F12", "F5"). */
static void TestKey(SDL_Scancode sc, bool down) {
    SDL_Event e;
    memset(&e, 0, sizeof(e));
    e.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    e.key.state = down ? SDL_PRESSED : SDL_RELEASED;
    e.key.keysym.scancode = sc;
    e.key.keysym.sym = SDL_GetKeyFromScancode(sc);
    e.key.windowID = SDL_GetWindowID(PlatformSdl_Window());
    SDL_PushEvent(&e);
}

extern "C" void Frontend_TestKeysAt(long frame) {
    const char *t = getenv("RH_KEY_AT");
    while (t != NULL && *t != 0) {
        long at = strtol(t, NULL, 10);
        const char *name = strchr(t, ':');
        if (name != NULL && (frame == at || frame == at + 3)) {
            char buf[32];
            size_t n = strcspn(name + 1, ",");
            if (n >= sizeof(buf)) n = sizeof(buf) - 1;
            memcpy(buf, name + 1, n);
            buf[n] = 0;
            SDL_Scancode sc = SDL_GetScancodeFromName(buf);
            if (sc != SDL_SCANCODE_UNKNOWN) TestKey(sc, frame == at);
        }
        t = strchr(t, ',');
        if (t != NULL) t++;
    }
}

/* RH_UI_KEYS=Down,Down,Return,... (tests): keys pressed into the menus through SDL's event
 * queue, one every 10 of the menus' frames (counted across the launcher and the pause menu);
 * "wait" passes a turn. Names are SDL's scancode names. */
void ScriptKeys() {
    static const char *next;
    static int tick, held;
    static SDL_Scancode down;
    if (next == NULL && getenv("RH_UI_KEYS") != NULL) {
        /* kept here, and not passed on to the program started again by Quit to launcher */
        static char keys[1024];
        snprintf(keys, sizeof(keys), "%s", getenv("RH_UI_KEYS"));
        SDL_setenv("RH_UI_KEYS", "", 1);
        next = keys;
    }
    if (next == NULL) return;
    tick++;
    if (tick % 10 == 8 && *next != '\0' && getenv("RH_UI_KEYSHOTS")) { /* RH_UI_KEYSHOTS=PREFIX: each key's result */
        static int shot;
        char path[512];
        snprintf(path, sizeof(path), "%s_%02d.bmp", getenv("RH_UI_KEYSHOTS"), shot++);
        PlatformSdl_RequestUiScreenshot(path);
    }
    if (held && --held == 0) {
        SDL_Event e;
        memset(&e, 0, sizeof(e));
        e.type = SDL_KEYUP;
        e.key.keysym.scancode = down;
        e.key.keysym.sym = SDL_GetKeyFromScancode(down);
        e.key.windowID = SDL_GetWindowID(PlatformSdl_Window());
        SDL_PushEvent(&e);
    }
    if (tick % 10 != 0 || *next == '\0') return;
    char name[32];
    size_t n = strcspn(next, ",");
    if (n >= sizeof(name)) n = sizeof(name) - 1;
    memcpy(name, next, n);
    name[n] = '\0';
    next += n + (next[n] == ',' ? 1 : 0);
    if (strcmp(name, "wait") == 0) return;
    down = SDL_GetScancodeFromName(name);
    if (down == SDL_SCANCODE_UNKNOWN) return;
    SDL_Event e;
    memset(&e, 0, sizeof(e));
    e.type = SDL_KEYDOWN;
    e.key.state = SDL_PRESSED;
    e.key.keysym.scancode = down;
    e.key.keysym.sym = SDL_GetKeyFromScancode(down);
    e.key.windowID = SDL_GetWindowID(PlatformSdl_Window());
    SDL_PushEvent(&e);
    held = 3;
    fprintf(stderr, "ui keys: %s\n", name);
}

void Pace(Uint64 start) {
    ScriptKeys();
    /* about 60 frames a second, whatever the vsync */
    Uint64 freq = SDL_GetPerformanceFrequency(), want = freq / 60;
    Uint64 spent = SDL_GetPerformanceCounter() - start;
    if (spent < want) SDL_Delay((Uint32)((want - spent) * 1000 / freq));
}

/* RH_UI_SHOT=FILE (tests): the screen named by RH_UI_PAGE (launcher, settings-general,
 * settings-controls, settings-graphics, settings-sound, pause, states, states-auto) saved as a BMP after its 20th (RH_UI_SHOT_FRAME)
 * frame; RH_UI_EXIT=1 leaves the launcher or pause menu after it. */
void ShotPage(Screen *screen) {
    const char *page = getenv("RH_UI_PAGE");
    if (page == NULL) return;
    if (strcmp(page, "states") == 0 || strcmp(page, "states-auto") == 0) {
        *screen = SCREEN_STATES;
        ui.autosDirty = true;
        ui.statesTab = ui.statesTabRequest = page[6] ? 1 : 0;
    }
    if (strncmp(page, "settings", 8) == 0) {
        ui.settingsFrom = *screen;
        *screen = SCREEN_SETTINGS;
        ui.tabRequest = strstr(page, "controls") ? TAB_CONTROLS
                        : strstr(page, "graphics") ? TAB_GRAPHICS
                        : strstr(page, "sound")    ? TAB_SOUND
                                                   : TAB_GENERAL;
    }
}

} // namespace

extern "C" {

BOOL Frontend_Init(void) {
    if (ui.init) return TRUE;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = NULL;
    io.LogFilename = NULL;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.ConfigNavCursorVisibleAlways = true;
    /* the platform side keeps no renderer: the presenter can change under it */
    if (!ImGui_ImplSDL2_InitForOther(PlatformSdl_Window())) return FALSE;
    ui.backend = BACKEND_NONE;
    if (!EnsureBackend()) return FALSE;
    ImGui::StyleColorsDark();
    ui.capture = -1;
    ui.tabRequest = -1;
    ui.statesTabRequest = -1;
    ui.shotPath = getenv("RH_UI_SHOT");
    ui.shotFrame = getenv("RH_UI_SHOT_FRAME") ? atoi(getenv("RH_UI_SHOT_FRAME")) : 20; /* the frame shot */
    PlatformSdl_SetUiHooks(EventHook, DrawHook);
    PlatformSdl_SetUiResetHook(ResetHook);
    PlatformSdl_SetWindowHook(WindowHook);
    PlatformSdl_SetPictureHook(PictureHook);
    ui.init = true;
    return TRUE;
}

void Frontend_Shutdown(void) {
    if (!ui.init) return;
    PlatformSdl_SetUiHooks(NULL, NULL);
    PlatformSdl_SetUiResetHook(NULL);
    PlatformSdl_SetWindowHook(NULL);
    PlatformSdl_SetPictureHook(NULL);
    ReleaseThumbs();
    ReleaseBackend();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();
    ui.init = false;
}

BOOL Frontend_RunLauncher(char *rom, size_t size) {
    ui.edit = *Port_GetConfig();
    ui.dirty = false;
    ui.screen = SCREEN_LAUNCHER;
    ui.focusFirst = true;
    ui.start = ui.exit = false;
    ui.frames = 0;
    snprintf(ui.rom, sizeof(ui.rom), "%s", ui.edit.rom);
    ui.romState = Frontend_CheckRom(ui.rom, FALSE, &ui.romMsg);
    /* the remembered ROM hashed again on a thread (and copied into the app's folder, if it
     * is not there yet: a build before kept it where it was picked) */
    ui.romHashPending = ui.romState != FRONTEND_ROM_BAD;
    if (ui.romHashPending) Frontend_RomJobStart(ui.rom);
    ui.romBefore = ui.rom[0] != '\0' && ui.romState == FRONTEND_ROM_BAD;
    ShotPage(&ui.screen);
    while (!ui.start && !ui.exit) {
        Uint64 t0 = SDL_GetPerformanceCounter();
        PortHostInput in;
        memset(&in, 0, sizeof(in));
        Platform_PollInput(&in);
        if (in.quit) ui.exit = true;
        PlatformSdl_PresentUi();
        if (ui.romHashPending) {
            int r = Frontend_RomJobPoll(NULL, &ui.romMsg);
            if (r >= 0) {
                char path[1100];
                ui.romHashPending = false;
                ui.romState = r;
                /* chosen before (a dump not the expected one taken anyway): its copy kept */
                Frontend_RomJobFinish(r != FRONTEND_ROM_BAD, path, sizeof(path));
                if (r != FRONTEND_ROM_BAD && strcmp(path, ui.rom) != 0) {
                    snprintf(ui.rom, sizeof(ui.rom), "%s", path);
                    snprintf(ui.edit.rom, sizeof(ui.edit.rom), "%s", path);
                    Apply();
                    Save();
                }
            }
        }
        if (ui.shotPath != NULL && ui.frames > ui.shotFrame + 1 && getenv("RH_UI_EXIT")) ui.exit = true;
        Pace(t0);
    }
    if (ui.screen == SCREEN_SETTINGS) Save();
    ui.screen = SCREEN_NONE;
    Frontend_RomJobFinish(FALSE, NULL, 0); /* a check still running (Exit) stopped */
#ifdef RH_GAME_MODULE
    Frontend_GameBuildFinish(); /* and a build */
#endif
    if (ui.exit) return FALSE;
    snprintf(rom, size, "%s", ui.rom);
    return TRUE;
}

int Frontend_PauseMenu(void) {
    ui.edit = *Port_GetConfig();
    ui.dirty = false;
    ui.screen = SCREEN_PAUSE;
    ui.focusFirst = true;
    ui.pauseDone = false;
    ui.pauseResult = FRONTEND_RESUME;
    ui.frames = 0;
    ShotPage(&ui.screen);
    while (!ui.pauseDone) {
        Uint64 t0 = SDL_GetPerformanceCounter();
        PortHostInput in;
        memset(&in, 0, sizeof(in));
        Platform_PollInput(&in);
        if (in.quit) {
            ui.pauseDone = true;
            ui.pauseResult = FRONTEND_EXIT;
        }
        Port_Redraw();
        if (ui.shotPath != NULL && ui.frames > ui.shotFrame + 1 && getenv("RH_UI_EXIT")) ui.pauseDone = true;
        Pace(t0);
    }
    Save();
    ui.screen = SCREEN_NONE;
    ReleaseThumbs();
    return ui.pauseResult;
}

void Frontend_SetStateHooks(FrontendStateSaveFn save, FrontendStateLoadFn load) {
    gSaveHook = save;
    gLoadHook = load;
}

void Frontend_Notice(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(gNotice, sizeof(gNotice), T(fmt), ap);
    va_end(ap);
    gNoticeAt = SDL_GetTicks();
    NoticePicDrop(); /* another notice's */
}

void Frontend_StateSaved(const char *path, int autoReason, BOOL ok, const char *err) {
    char label[64], bmp[1200];
    StateLabel(path, label, sizeof(label));
    if (!ok) {
        Frontend_Notice("%s: not saved (%s)", label, err != NULL ? Frontend_Reason(err) : T("error"));
        return;
    }
    /* the picture from the next frame shown (the one the state was saved at, or the paused one) */
    Frontend_ThumbPath(path, bmp, sizeof(bmp));
    remove(bmp);
    {
        char old[1200]; /* a build before's picture of this state */
        size_t n = strlen(bmp);
        snprintf(old, sizeof(old), "%s", bmp);
        if (n > 4) memcpy(old + n - 4, ".bmp", 4), remove(old);
    }
    PlatformSdl_RequestThumbnail(bmp);
    Thumb *t = FindThumb(bmp, false);
    if (t != NULL) t->reloadAt = ui.frames + 3;
    ui.autosDirty = true;
    if (autoReason) {
        Frontend_PruneAutosaves(Port_GetConfig()->autosaveMax); /* quietly: no notice */
    } else {
        Frontend_Notice("Saved %s", label);
        gNoticePic.want = true; /* its picture follows, when the next frame is shown */
    }
}

void Frontend_StateLoaded(const char *path, BOOL ok, const char *err) {
    char label[64];
    StateLabel(path, label, sizeof(label));
    if (ok) Frontend_Notice("Loaded %s", label);
    else if (Frontend_FileTime(path) == 0) Frontend_Notice("%s is empty", label);
    else if (Frontend_OtherRom(path) != NULL) Frontend_Notice("%s is the %s ROM's: not loaded", label, T(Frontend_OtherRom(path)));
    else Frontend_Notice("%s: not loaded (%s)", label, err != NULL ? Frontend_Reason(err) : T("error"));
}

BOOL Frontend_QuickSlotPath(char *out, size_t n) {
    return Frontend_SlotPath(Port_GetConfig()->stateSlot, out, n);
}

BOOL Frontend_MayQuickSave(void) {
    char path[1100];
    const char *other = Frontend_QuickSlotPath(path, sizeof(path)) ? Frontend_OtherRom(path) : NULL;
    if (other == NULL) return TRUE;
    Frontend_Notice("Slot %d is the %s ROM's: not saved over. Choose another quick slot.", Port_GetConfig()->stateSlot, T(other));
    return FALSE;
}

void Frontend_ChangeQuickSlot(int delta) {
    PortConfig cfg = *Port_GetConfig();
    char path[1100], when[64];
    cfg.stateSlot = ((cfg.stateSlot - 1 + delta) % PORT_STATE_SLOTS + PORT_STATE_SLOTS) % PORT_STATE_SLOTS + 1;
    Port_ApplyConfig(&cfg);
    Port_SaveConfig(&cfg, Port_ConfigPath());
    long long t = Frontend_SlotPath(cfg.stateSlot, path, sizeof(path)) ? Frontend_FileTime(path) : 0;
    if (t != 0) {
        const char *other = Frontend_OtherRom(path);
        FormatTime(t, when, sizeof(when));
        if (other != NULL) Frontend_Notice("Quick slot %d  (%s, %s ROM only)", cfg.stateSlot, when, T(other));
        else Frontend_Notice("Quick slot %d  (%s)", cfg.stateSlot, when);
    } else {
        Frontend_Notice("Quick slot %d  (empty)", cfg.stateSlot);
    }
}

} // extern "C"
