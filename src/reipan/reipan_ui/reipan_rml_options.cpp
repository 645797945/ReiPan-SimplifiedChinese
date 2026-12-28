#include "reipan_rml_options.h"
#include "reipan_rml_common.h"
#include "reipan_rmlui.h"
#include "reipan_ui.h"
#include "reipan_ui_locale.h"
#include "../io/reipan_input.h"
#include "../reipan_config.h"
#include "../reipan_crt.h"
#include "../rendering/reipan_renderer.h"
#include "../gameplay/reipan_over_shoulder.h"
#include "../io/reipan_game_mouse.h"
#include "../io/reipan_gyro.h"
#include "../io/reipan_haptics.h"

#include "outgame/option.h"             // GetOptionWrk, OptionInit, OptionApplySound

#include <RmlUi/Core.h>

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_log.h>
#include <SDL3/SDL_mouse.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_timer.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
using ReiPanUiLocale::Translate;
using ReiPanUiLocale::UiText;

constexpr const char *kDocumentPath = "resources/rml/options.rml";

/* UTF-8 for the step arrows either side of a value. */
constexpr const char *kArrowLeft = "\xE2\x80\xB9";
constexpr const char *kArrowRight = "\xE2\x80\xBA";

using Text = std::function<std::string()>;

enum class RowKind
{
    Heading,
    Choice,
    Slider,
    Action,
    /* One of the game's buttons or stick directions, with a cell for the
     * keyboard and one for the controller. */
    Binding,
};

/* A binding row's two cells. */
enum BindingCell
{
    kCellKeyboard = 0,
    kCellController = 1,
    kCellCount = 2,
};

struct Row
{
    RowKind kind = RowKind::Heading;
    std::string label;
    Text help;
    /* Greyed and passed over by the cursor while this says no. */
    std::function<bool()> enabled;
    /* A setting reipan_input owns, which has to arm the save itself. */
    bool input_setting = false;

    /* Choice: an index into names (or count_of when how many there are
     * depends on the hardware). */
    std::vector<std::string> names;
    std::function<int()> count_of;
    std::function<std::string(int)> name_of;
    std::function<int()> get;
    std::function<void(int)> set;

    /* Slider.  `step` is added -- or, logarithmic, multiplied. */
    std::function<float()> get_value;
    std::function<void(float)> set_value;
    float min = 0.0f;
    float max = 1.0f;
    float step = 0.05f;
    bool logarithmic = false;
    std::function<std::string(float)> format;

    /* Action. */
    std::string action;
    std::function<void()> run;

    /* Binding: one of reipan_input's buttons, or one way of one of its stick
     * axes (side -1 toward 0, +1 toward 255); the name it goes by outside its
     * section; and the cell the cursor is on. */
    int bind_button = -1;
    int bind_stick = -1;
    int bind_side = 0;
    std::string full_label;
    int cell = kCellKeyboard;

    /* Built elements, and what they show, so a refresh only touches what
     * changed. */
    Rml::Element *element = nullptr;
    Rml::Element *value = nullptr;
    Rml::Element *track = nullptr;
    Rml::Element *fill = nullptr;
    Rml::Element *cells[kCellCount] = {};
    std::string shown_value;
    float shown_fill = -1.0f;
    int shown_enabled = -1;
    std::string shown_cells[kCellCount];
    int shown_cell_state[kCellCount] = {-1, -1};

    bool Selectable() const
    {
        return kind != RowKind::Heading && IsEnabled();
    }
    bool IsEnabled() const
    {
        return !enabled || enabled();
    }
    int Count() const
    {
        return count_of ? count_of() : (int)names.size();
    }
    std::string NameOf(int index) const
    {
        if (name_of)
            return name_of(index);
        return index >= 0 && index < (int)names.size() ? names[index] : "";
    }
};

struct Page
{
    const char *id;
    const char *name;
    std::vector<Row> rows;
    Rml::Element *element = nullptr;
    Rml::Element *tab = nullptr;
    int selected = -1;
};

struct DisplaySettings
{
    int window_mode;
    int width;
    int height;
    int render_mode;
    float render_scale;

    bool operator==(const DisplaySettings &) const = default;
};

struct WindowSize
{
    int width;
    int height;
};

struct RowRef
{
    int page;
    int row;
};

class Listener final : public Rml::EventListener
{
public:
    void ProcessEvent(Rml::Event &event) override;
};

/* A binding cell waiting for its key, button or stick. */
struct Capture
{
    bool active = false;
    RowRef row = {-1, -1};
    int cell = kCellKeyboard;
};

/* The key, button or axis that ended a capture, kept from the menu until it
 * is let go: a REIPAN_SRC_* kind and its code. */
struct Held
{
    int kind = REIPAN_SRC_NONE;
    int code = 0;
    Uint64 until = 0;
};

/* Something a control answers to, and the control: a button (0..15) or a
 * stick direction (100 + stick * 2 + side), and its name. */
struct Use
{
    int owner;
    std::string label;
    ReiPan_InputSource src;
};

struct OptionsState
{
    Rml::Context *context = nullptr;
    Rml::ElementDocument *document = nullptr;
    Rml::Element *tabs = nullptr;
    Rml::Element *pages_root = nullptr;
    Rml::Element *help = nullptr;
    Rml::Element *prompts = nullptr;
    std::vector<Page> pages;
    std::unordered_map<Rml::Element *, RowRef> row_of;
    int page = 0;
    int from = REIPAN_RML_OPTIONS_FROM_PAUSE;
    bool open = false;
    RowRef dragging = {-1, -1};
    std::string shown_help;
    std::string shown_prompts;
    ReiPanRmlCommon::ConfirmDialog confirm;
    Rml::Element *capture_dialog = nullptr;
    Rml::Element *capture_label = nullptr;
    Rml::Element *capture_note = nullptr;
    Capture capture;
    Held held;
    std::vector<Use> uses;
    Uint64 capture_deadline = 0;
    DisplaySettings pending_display{};
    DisplaySettings before_preview{};
    bool preview_window_page = false;
    Uint64 preview_deadline = 0;
    unsigned preview_seconds = 0;
};

OptionsState g_opt;
Listener g_listener;

/* ---------------------------------------------------------------------------
 *  Rows.
 * ------------------------------------------------------------------------ */

Text Fixed(const char *text)
{
    return [text] { return std::string(text); };
}

Row Heading(const char *label)
{
    Row row;
    row.kind = RowKind::Heading;
    row.label = label;
    return row;
}

Row Choice(const char *label, Text help, std::vector<std::string> names,
           std::function<int()> get, std::function<void(int)> set)
{
    Row row;
    row.kind = RowKind::Choice;
    row.label = label;
    row.help = std::move(help);
    row.names = std::move(names);
    row.get = std::move(get);
    row.set = std::move(set);
    return row;
}

Row Toggle(const char *label, Text help, std::function<bool()> get,
           std::function<void(bool)> set, const char *off = "Off",
           const char *on = "On")
{
    return Choice(label, std::move(help), {off, on},
                  [get] { return get() ? 1 : 0; },
                  [set](int value) { set(value != 0); });
}

Row Slider(const char *label, Text help, float min, float max, float step,
           std::function<float()> get, std::function<void(float)> set,
           std::function<std::string(float)> format)
{
    Row row;
    row.kind = RowKind::Slider;
    row.label = label;
    row.help = std::move(help);
    row.min = min;
    row.max = max;
    row.step = step;
    row.get_value = std::move(get);
    row.set_value = std::move(set);
    row.format = std::move(format);
    return row;
}

Row Action(const char *label, Text help, const char *action,
           std::function<void()> run)
{
    Row row;
    row.kind = RowKind::Action;
    row.label = label;
    row.help = std::move(help);
    row.action = action;
    row.run = std::move(run);
    return row;
}

Row &When(Row &&row, std::function<bool()> enabled)
{
    row.enabled = std::move(enabled);
    return row;
}

std::string Printf(const char *format, double value)
{
    char text[64];
    SDL_snprintf(text, sizeof(text), format, value);
    return text;
}

std::function<std::string(float)> Format(const char *format)
{
    const char *localized = Translate(format).data();
    return [localized](float value) { return Printf(localized, value); };
}

std::function<std::string(float)> Percent(float scale)
{
    return [scale](float value) {
        return Printf("%.0f%%", (double)(value * scale));
    };
}

/* ---------------------------------------------------------------------------
 *  The game's own options.
 *
 *  The option work's live settings are what the game reads -- the pad layout
 *  every frame (PadKeyUpdate), the control scheme (PlyrCtrlOptCheck), the
 *  brightness filter, vibration and subtitles where they happen -- and what a
 *  save stores.  The game's option screens edit them in place too and keep
 *  copies only to undo a cancel, so an edit here is an OK there.  The sound
 *  layer is told at once, as phase 7's after step tells it every frame.
 * ------------------------------------------------------------------------ */

/* The game's two volumes run 0..19 (OptionGetSndVolume0/1). */
constexpr int kVolumeSteps = 19;
/* The brightness level runs 0..11 and starts at 6 (OptionInit). */
constexpr int kBrightnessLevels = 12;

OPTION_DAT &GameOptions()
{
    return GetOptionWrk()->now;
}

void SetGameVolume(signed char &volume, float value)
{
    volume = (signed char)std::clamp((int)std::lround(value), 0, kVolumeSteps);
    OptionApplySound();
}

Row RestorePageDefaults(std::function<void()> restore)
{
    return Action("Restore defaults", Fixed("Restore this page to its default settings."),
                  "Restore", [restore = std::move(restore)] {
        g_opt.confirm.Open(std::string(Translate("Restore this page to its default settings?")), "",
                           restore);
    });
}

/* What the layouts of pad_key_cfg (system/pad/pad_ctrl.c) put on the
 * camera's buttons. */
std::string ButtonLayoutHelp()
{
    static const char *const kLayouts[] = {
        UiText("Type A: Triangle raises the Camera Obscura, Cross or R1 takes the "
               "picture and L1 a lens shot."),
        UiText("Type B: Triangle raises the Camera Obscura, Cross or R1 takes the "
               "picture and Circle a lens shot."),
        UiText("Type C: R1 raises the Camera Obscura, Cross takes the picture and "
               "Triangle or L1 a lens shot."),
        UiText("Type D: A confirms, B cancels, LT raises the Camera Obscura, RT takes "
               "the picture (hold to charge), LB switches lens slots, RB fires a lens "
               "shot, Y flashes."),
    };
    const int layout = std::clamp((int)GameOptions().pad_cfg, 0, 3);
    return std::string(UiText("The game's button layouts. ")) + kLayouts[layout];
}

Page GamePage()
{
    Page page{"game", "Game", {}};
    std::vector<Row> &rows = page.rows;

    rows.push_back(Toggle(
        "Use HD Fonts when available",
        Fixed("Use matching HD font textures when installed; otherwise use the original fonts."),
        [] { return reipan_config.renderer.hd_fonts != 0; },
        [](bool on) {
            reipan_config.renderer.hd_fonts = on ? 1 : 0;
            ReiPan_ConfigSave();
        }));
    rows.push_back(Toggle(
        "Vibration", Fixed("Let the controller shake when the game calls for it."),
        [] { return GameOptions().vibration != 0; },
        [](bool on) { GameOptions().vibration = on ? 1 : 0; }));
    rows.push_back(Toggle(
        "Subtitles", Fixed("Captions under the spoken lines of the cutscenes."),
        [] { return GameOptions().subtitle != 0; },
        [](bool on) { GameOptions().subtitle = on ? 1 : 0; }));
    rows.push_back(Toggle(
        "Minimap",
        Fixed("A small map of the rooms around you in the corner of the screen. Rooms you have not been in are not on it."),
        [] { return reipan_config.minimap != 0; },
        [](bool on) {
            reipan_config.minimap = on ? 1 : 0;
            ReiPan_ConfigSave();
        }));
    rows.push_back(Slider(
        "Ladder speed",
        Fixed("Climb speed on ladders, up and down. Stairs, beams and roof tiles run normally when the run button is held."),
        1.0f, 2.5f, 0.05f,
        [] { return reipan_config.ladder_speed; },
        [](float value) {
            reipan_config.ladder_speed = std::clamp(value, 1.0f, 2.5f);
            ReiPan_ConfigSave();
        },
        [](float value) { return Printf("%.2fx", (double)value); }));
    rows.push_back(Slider(
        "Brightness",
        [] {
            return std::string(UiText(
                       "The game's own brightness filter over the world, in "
                       "twelve steps; it starts on 7. ")) +
                   (g_opt.from == REIPAN_RML_OPTIONS_FROM_PAUSE
                        ? UiText("It shows once play resumes.")
                        : UiText("It shows once play starts."));
        },
        0.0f, (float)(kBrightnessLevels - 1), 1.0f,
        [] { return (float)GameOptions().b00; },
        [](float value) {
            GameOptions().b00 = (u_char)std::clamp((int)std::lround(value), 0,
                                                   kBrightnessLevels - 1);
        },
        [](float value) { return Printf("%.0f", (double)value + 1.0); }));

    rows.push_back(Heading(""));
    rows.push_back(RestorePageDefaults([] {
        OPTION_WRK defaults{};
        OptionInit(&defaults);
        GameOptions().b00 = defaults.now.b00;
        GameOptions().vibration = defaults.now.vibration;
        GameOptions().subtitle = defaults.now.subtitle;
        reipan_config.renderer.hd_fonts = ReiPan_ConfigGetDefaults()->renderer.hd_fonts;
        reipan_config.minimap = ReiPan_ConfigGetDefaults()->minimap;
        reipan_config.ladder_speed = ReiPan_ConfigGetDefaults()->ladder_speed;
        ReiPan_ConfigCaptureAndSave();
    }));
    return page;
}

Page AudioPage()
{
    Page page{"audio", "Audio", {}};
    std::vector<Row> &rows = page.rows;

    rows.push_back(Choice(
        "Sound output", Fixed("Stereo, or both speakers carrying the same mix."),
        {"Stereo", "Mono"}, [] { return GameOptions().mono != 0 ? 1 : 0; },
        [](int mono) {
            GameOptions().mono = (u_char)mono;
            OptionApplySound();
        }));
    rows.push_back(Slider(
        "Sound effects", Fixed("The level of the game's sound effects."),
        0.0f, (float)kVolumeSteps, 1.0f,
        [] { return (float)GameOptions().vol_ch0; },
        [](float value) { SetGameVolume(GameOptions().vol_ch0, value); },
        Percent(100.0f / (float)kVolumeSteps)));
    rows.push_back(Slider(
        "BG music", Fixed("The level of the music."), 0.0f,
        (float)kVolumeSteps, 1.0f, [] { return (float)GameOptions().vol_ch1; },
        [](float value) { SetGameVolume(GameOptions().vol_ch1, value); },
        Percent(100.0f / (float)kVolumeSteps)));
    rows.push_back(Heading(""));
    rows.push_back(RestorePageDefaults([] {
        OPTION_WRK defaults{};
        OptionInit(&defaults);
        GameOptions().mono = defaults.now.mono;
        GameOptions().vol_ch0 = defaults.now.vol_ch0;
        GameOptions().vol_ch1 = defaults.now.vol_ch1;
        OptionApplySound();
    }));
    return page;
}

/* ---------------------------------------------------------------------------
 *  The port's settings -- the overlay's Settings menu.  The overlay's
 *  settle-and-save notices every renderer change and writes reipan.ini.
 * ------------------------------------------------------------------------ */

bool HdrActive()
{
    return ReiPan_RendererGetHdrActive() != 0;
}

void SetGrade(int which, float value)
{
    float grade[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    ReiPan_RendererGetGrade(&grade[0], &grade[1], &grade[2], &grade[3]);
    grade[which] = value;
    ReiPan_RendererSetGrade(grade[0], grade[1], grade[2], grade[3]);
}

float GetGrade(int which)
{
    float grade[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    ReiPan_RendererGetGrade(&grade[0], &grade[1], &grade[2], &grade[3]);
    return grade[which];
}

std::string HdrHelp()
{
    float white = 0.0f;
    float peak = 0.0f;
    ReiPan_RendererGetHdrDisplayInfo(&white, &peak);
    std::string text = HdrActive() ? UiText("Presenting in HDR.") : UiText("Presenting in SDR.");
    if (white > 0.0f)
    {
        char note[160];
        SDL_snprintf(note, sizeof(note),
                     UiText(" The display reports SDR white at %.0f nits and a "
                            "%.0f nit peak."),
                     (double)white, (double)peak);
        text += note;
    }
    if (HdrActive() && ReiPan_RendererHdrIsFullPrecision() == 0)
    {
        text += UiText(" The scene is 8-bit; restart with HDR on for 10-bit.");
    }
    return text;
}

DisplaySettings CurrentDisplay()
{
    DisplaySettings settings{};
    settings.window_mode = ReiPan_RendererGetWindowMode();
    ReiPan_RendererGetWindowedSize(&settings.width, &settings.height);
    ReiPan_RendererGetRenderResolution(&settings.render_mode, &settings.render_scale);
    return settings;
}

void CopyResolutionPage(DisplaySettings &target, const DisplaySettings &source,
                        bool window_page)
{
    if (window_page)
    {
        target.window_mode = source.window_mode;
        target.width = source.width;
        target.height = source.height;
    }
    else
    {
        target.render_mode = source.render_mode;
        target.render_scale = source.render_scale;
    }
}

bool ApplyDisplay(const DisplaySettings &settings)
{
    const DisplaySettings active = CurrentDisplay();
    ReiPan_RendererSetWindowMode(settings.window_mode);
    if (ReiPan_RendererGetWindowMode() != settings.window_mode ||
        ((active.width != settings.width || active.height != settings.height ||
          (active.window_mode != settings.window_mode &&
           settings.window_mode == REIPAN_WINDOW_MODE_WINDOWED)) &&
         !ReiPan_RendererSetWindowedSize(settings.width, settings.height)))
        return false;
    ReiPan_RendererSetRenderResolution(settings.render_mode, settings.render_scale);
    return true;
}

void CancelDisplayPreview()
{
    if (g_opt.preview_deadline == 0)
        return;
    ApplyDisplay(g_opt.before_preview);
    CopyResolutionPage(g_opt.pending_display, CurrentDisplay(), g_opt.preview_window_page);
    g_opt.preview_deadline = 0;
}

void PreviewDisplay(bool window_page, std::function<void()> on_keep = {})
{
    constexpr unsigned seconds = 15;
    g_opt.before_preview = CurrentDisplay();
    DisplaySettings target = g_opt.before_preview;
    CopyResolutionPage(target, g_opt.pending_display, window_page);
    if (target == g_opt.before_preview)
    {
        if (on_keep)
            on_keep();
        return;
    }
    g_opt.preview_window_page = window_page;
    g_opt.preview_deadline = SDL_GetTicks() + seconds * 1000;
    if (!ApplyDisplay(target))
    {
        CancelDisplayPreview();
        g_opt.confirm.Open(std::string(Translate("Could not apply these display settings.")), "", nullptr);
        return;
    }
    CopyResolutionPage(g_opt.pending_display, CurrentDisplay(), window_page);
    g_opt.preview_seconds = 0;
    g_opt.confirm.Open(std::string(Translate("Keep these display settings?")), "",
                       [on_keep = std::move(on_keep)] {
                           g_opt.preview_deadline = 0;
                           if (on_keep)
                               on_keep();
                           ReiPan_ConfigCaptureAndSave();
                       }, CancelDisplayPreview);
}

void UpdateDisplayPreview()
{
    if (g_opt.preview_deadline == 0)
        return;
    const Uint64 now = SDL_GetTicks();
    if (now >= g_opt.preview_deadline)
    {
        CancelDisplayPreview();
        g_opt.confirm.Close();
        return;
    }
    const unsigned seconds = static_cast<unsigned>((g_opt.preview_deadline - now + 999) / 1000);
    if (seconds != g_opt.preview_seconds)
    {
        g_opt.preview_seconds = seconds;
        char buffer[96];
        SDL_snprintf(buffer, sizeof(buffer), UiText("Reverting in %u seconds."), seconds);
        g_opt.confirm.SetNote(buffer);
    }
}

Row ApplyDisplayRow(bool window_page)
{
    return When(Action("Apply", Text(), "Apply", [window_page] {
        PreviewDisplay(window_page);
    }), [window_page] {
        const DisplaySettings active = CurrentDisplay();
        const auto &pending = g_opt.pending_display;
        return window_page ? pending.window_mode != active.window_mode ||
                                 pending.width != active.width || pending.height != active.height
                           : pending.render_mode != active.render_mode ||
                                 pending.render_scale != active.render_scale;
    });
}

Page DisplayPage()
{
    Page page{"display", "Display", {}};
    std::vector<Row> &rows = page.rows;

    rows.push_back(Choice(
        "Window", Fixed("A window on the desktop, or the whole screen. Alt+Enter "
                        "switches too."),
        {"Windowed", "Borderless fullscreen"},
        [] { return g_opt.pending_display.window_mode; },
        [](int mode) { g_opt.pending_display.window_mode = mode; }));
    static constexpr WindowSize presets[] = {
        {640, 448}, {960, 720}, {1024, 768}, {1280, 720}, {1280, 896},
        {1366, 768}, {1440, 900}, {1600, 900}, {1920, 1080}, {1920, 1200},
        {2560, 1080}, {2560, 1440}, {3440, 1440}, {3840, 2160},
    };
    const DisplaySettings current = CurrentDisplay();
    std::vector<WindowSize> sizes(std::begin(presets), std::end(presets));
    const auto has_current = [&] {
        return std::any_of(sizes.begin(), sizes.end(), [&](const WindowSize &size) {
            return size.width == current.width && size.height == current.height;
        });
    };
    if (!has_current())
        sizes.insert(sizes.begin(), {current.width, current.height});
    std::vector<std::string> names;
    for (const WindowSize &size : sizes)
        names.push_back(std::to_string(size.width) + " x " + std::to_string(size.height));
    rows.push_back(When(Choice(
        "Windowed resolution", Fixed("Borderless fullscreen uses the desktop resolution."),
        std::move(names), [sizes] {
            for (size_t i = 0; i < sizes.size(); ++i)
            {
                if (sizes[i].width == g_opt.pending_display.width &&
                    sizes[i].height == g_opt.pending_display.height)
                    return static_cast<int>(i);
            }
            return 0;
        }, [sizes](int index) {
            g_opt.pending_display.width = sizes[index].width;
            g_opt.pending_display.height = sizes[index].height;
        }), [] { return g_opt.pending_display.window_mode == REIPAN_WINDOW_MODE_WINDOWED; }));
    rows.push_back(ApplyDisplayRow(true));
    rows.push_back(Choice(
        "Aspect ratio",
        Fixed("Auto fills the window and shows more of the world at the "
              "sides. Original keeps the PS2's 640x448 framing."),
        {"Auto", "Original (PS2)", "4:3", "16:9", "16:10", "Custom"},
        [] {
            int mode = REIPAN_ASPECT_AUTO;
            ReiPan_RendererGetAspectMode(&mode, nullptr);
            return mode;
        },
        [](int mode) {
            float custom = 16.0f / 9.0f;
            ReiPan_RendererGetAspectMode(nullptr, &custom);
            ReiPan_RendererSetAspectMode(mode, custom);
        }));
    rows.push_back(When(
        Slider("Custom ratio", Fixed("Width over height, for Custom."), 0.5f,
               5.0f, 0.05f,
               [] {
                   float custom = 16.0f / 9.0f;
                   ReiPan_RendererGetAspectMode(nullptr, &custom);
                   return custom;
               },
               [](float ratio) {
                   ReiPan_RendererSetAspectMode(REIPAN_ASPECT_CUSTOM, ratio);
               },
               Format("%.2f : 1")),
        [] {
            int mode = REIPAN_ASPECT_AUTO;
            ReiPan_RendererGetAspectMode(&mode, nullptr);
            return mode == REIPAN_ASPECT_CUSTOM;
        }));

    rows.push_back(Heading("Picture"));
    static const char *const kGradeNames[] = {"Brightness", "Contrast",
                                              "Gamma", "Saturation"};
    static const float kGradeRange[4][2] = {
        {0.25f, 2.0f}, {0.5f, 2.0f}, {0.5f, 2.5f}, {0.0f, 2.0f}};
    static const char *const kGradeHelp[] = {
        "Brightness of the finished picture, after the game's own filter.",
        "Spread between the darkest and lightest tones.",
        "Lifts or deepens the mid-tones without touching black or white.",
        "Strength of colour; 0 is black and white."};
    for (int i = 0; i < 4; i++)
    {
        rows.push_back(Slider(
            kGradeNames[i], Fixed(kGradeHelp[i]), kGradeRange[i][0],
            kGradeRange[i][1], 0.05f, [i] { return GetGrade(i); },
            [i](float value) { SetGrade(i, value); }, Format("%.2f")));
    }
    rows.push_back(Heading("HDR"));
    rows.push_back(Choice(
        "HDR output", HdrHelp, {"Off", "Auto", "scRGB", "HDR10"},
        [] { return ReiPan_RendererGetHdrMode(); },
        [](int mode) { ReiPan_RendererSetHdrMode(mode); }));
    rows.push_back(When(
        Choice("Paper white",
               Fixed("How bright the game's white is in HDR: the system's SDR "
                     "white, or a level of your own."),
               {"Follow system", "Manual"},
               [] { return ReiPan_RendererGetHdrPaperWhite() > 0.0f ? 1 : 0; },
               [](int manual) {
                   float paper = 0.0f;
                   ReiPan_RendererGetHdrEffective(&paper, nullptr);
                   ReiPan_RendererSetHdrPaperWhite(
                       manual != 0 ? (paper > 0.0f ? paper : 200.0f) : 0.0f);
               }),
        HdrActive));
    rows.push_back(When(
        Slider("Paper white level", Fixed("Nits for the game's white."), 50.0f,
               1000.0f, 10.0f,
               [] {
                   float paper = 0.0f;
                   ReiPan_RendererGetHdrEffective(&paper, nullptr);
                   return paper;
               },
               [](float nits) { ReiPan_RendererSetHdrPaperWhite(nits); },
               Format("%.0f nits")),
        [] { return HdrActive() && ReiPan_RendererGetHdrPaperWhite() > 0.0f; }));
    rows.push_back(When(
        Choice("Peak brightness",
               Fixed("The brightest the picture may go: what the display "
                     "reports, or a level of your own."),
               {"Follow display", "Manual"},
               [] { return ReiPan_RendererGetHdrPeak() > 0.0f ? 1 : 0; },
               [](int manual) {
                   float peak = 0.0f;
                   ReiPan_RendererGetHdrEffective(nullptr, &peak);
                   ReiPan_RendererSetHdrPeak(
                       manual != 0 ? (peak > 0.0f ? peak : 1000.0f) : 0.0f);
               }),
        HdrActive));
    rows.push_back(When(
        Slider("Peak level", Fixed("Nits at the top of the range."), 100.0f,
               4000.0f, 50.0f,
               [] {
                   float peak = 0.0f;
                   ReiPan_RendererGetHdrEffective(nullptr, &peak);
                   return peak;
               },
               [](float nits) { ReiPan_RendererSetHdrPeak(nits); },
               Format("%.0f nits")),
        [] { return HdrActive() && ReiPan_RendererGetHdrPeak() > 0.0f; }));
    rows.push_back(When(
        Slider("Highlight expansion",
               Fixed("Stretches the brightest tones into the HDR headroom. "
                     "0 invents nothing -- the faithful setting."),
               0.0f, 1.0f, 0.05f,
               [] {
                   float strength = 0.0f;
                   float knee = 0.0f;
                   ReiPan_RendererGetHdrExpansion(&strength, &knee);
                   return strength;
               },
               [](float strength) {
                   float old_strength = 0.0f;
                   float knee = 0.0f;
                   ReiPan_RendererGetHdrExpansion(&old_strength, &knee);
                   ReiPan_RendererSetHdrExpansion(strength, knee);
               },
               Format("%.2f")),
        HdrActive));
    rows.push_back(When(
        Slider("Expansion knee", Fixed("Where in the range the stretch begins."),
               0.5f, 1.0f, 0.05f,
               [] {
                   float strength = 0.0f;
                   float knee = 0.0f;
                   ReiPan_RendererGetHdrExpansion(&strength, &knee);
                   return knee;
               },
               [](float knee) {
                   float strength = 0.0f;
                   float old_knee = 0.0f;
                   ReiPan_RendererGetHdrExpansion(&strength, &old_knee);
                   ReiPan_RendererSetHdrExpansion(strength, knee);
               },
               Format("%.2f")),
        HdrActive));
    rows.push_back(Heading(""));
    rows.push_back(RestorePageDefaults([] {
        const auto &d = ReiPan_ConfigGetDefaults()->renderer;
        g_opt.pending_display.window_mode = d.window_mode;
        g_opt.pending_display.width = d.window_width;
        g_opt.pending_display.height = d.window_height;
        PreviewDisplay(true, [] {
            const auto &defaults = ReiPan_ConfigGetDefaults()->renderer;
            ReiPan_RendererSetAspectMode(defaults.aspect_mode, defaults.aspect_ratio);
            ReiPan_RendererSetGrade(defaults.grade_brightness, defaults.grade_contrast,
                                    defaults.grade_gamma, defaults.grade_saturation);
            ReiPan_RendererSetHdrMode(defaults.hdr_mode);
            ReiPan_RendererSetHdrPaperWhite(defaults.hdr_paper_white);
            ReiPan_RendererSetHdrPeak(defaults.hdr_peak);
            ReiPan_RendererSetHdrExpansion(defaults.hdr_expansion, defaults.hdr_expansion_knee);
            ReiPan_ConfigCaptureAndSave();
        });
    }));
    return page;
}

Page CrtPage()
{
    Page page{"crt", "CRT Filter", {}};
    const auto enabled = [] { return reipan_config.renderer.crt.enabled != 0; };
    page.rows.push_back(Toggle(
        "CRT Filter", Fixed("Run the picture through the CRT filter."), enabled,
        [](bool on) { reipan_config.renderer.crt.enabled = on; }));
    for (const auto &field : kReiPanCrtFields)
    {
        const auto member = field.member;
        page.rows.push_back(When(
            Slider(field.label, Text(), field.minimum, field.maximum, field.step,
                   [member] { return reipan_config.renderer.crt.*member; },
                   [member](float value) { reipan_config.renderer.crt.*member = value; },
                   Format(field.step < 0.01f ? "%.3f" : "%.2f")),
            enabled));
    }
    page.rows.push_back(Heading(""));
    page.rows.push_back(RestorePageDefaults([] {
        reipan_config.renderer.crt = kReiPanCrtDefaults;
        ReiPan_ConfigCaptureAndSave();
    }));
    return page;
}

int Log2(int value)
{
    int bits = 0;
    while (value > 1)
    {
        value >>= 1;
        bits++;
    }
    return bits;
}

bool Smoothing()
{
    return ReiPan_RendererGetExtraPresents() != 0;
}

void GetFinder(int *enable, float values[4])
{
    ReiPan_RendererGetFinderMask(enable, &values[0], &values[1], &values[2],
                                 &values[3]);
}

void SetFinderValue(int which, float value)
{
    int enable = 0;
    float values[4] = {};
    GetFinder(&enable, values);
    values[which] = value;
    ReiPan_RendererSetFinderMask(enable, values[0], values[1], values[2],
                                 values[3]);
}

bool FinderOn()
{
    int enable = 0;
    float values[4] = {};
    GetFinder(&enable, values);
    return enable != 0;
}

/* AUTO and the backends this platform has, in the order the row steps through
 * them. */
std::vector<int> Backends()
{
    std::vector<int> backends;
    for (int i = 0; i < REIPAN_BACKEND_COUNT; i++)
    {
        if (ReiPan_RendererBackendIsAvailable(i) != 0)
        {
            backends.push_back(i);
        }
    }
    return backends;
}

std::string BackendHelp()
{
    const auto asked = Translate(ReiPan_RendererGetBackendLabel(ReiPan_RendererGetBackend()));
    const auto active = Translate(ReiPan_RendererGetBackendLabel(ReiPan_RendererGetBackendActive()));
    char note[256];
    SDL_snprintf(note, sizeof(note),
                 UiText("Which graphics API draws the game. Auto suits most systems. Drawing with %s now."),
                 active.data());
    std::string text = note;
    switch (ReiPan_RendererGetBackendStatus())
    {
    case REIPAN_BACKEND_STATUS_RESTART:
        SDL_snprintf(note, sizeof(note), UiText(" Restart ReiPan to switch to %s."), asked.data());
        text += note;
        break;
    case REIPAN_BACKEND_STATUS_FALLBACK:
        SDL_snprintf(note, sizeof(note), UiText(" %s could not be started."), asked.data());
        text += note;
        break;
    case REIPAN_BACKEND_STATUS_OVERRIDDEN:
        text += UiText(" SDL_GPU_DRIVER is set and overrides this setting.");
        break;
    default:
        break;
    }
    return text;
}

Page GraphicsPage()
{
    Page page{"graphics", "Graphics", {}};
    std::vector<Row> &rows = page.rows;

    {
        const std::vector<int> backends = Backends();
        std::vector<std::string> names;
        for (int backend : backends)
        {
            names.push_back(ReiPan_RendererGetBackendLabel(backend));
        }
        rows.push_back(Choice(
            "Graphics API", BackendHelp, std::move(names),
            [backends] {
                /* Not in the list: a settings file from another system.  It
                 * runs as Auto here, so that is what the row says. */
                const auto at = std::find(backends.begin(), backends.end(),
                                          ReiPan_RendererGetBackend());
                return at != backends.end() ? (int)(at - backends.begin()) : 0;
            },
            [backends](int index) {
                if (index >= 0 && index < (int)backends.size())
                {
                    ReiPan_RendererSetBackend(backends[index]);
                }
            }));
    }
    rows.push_back(Toggle(
        "Vertical sync",
        [] {
            if (ReiPan_RendererGetVsync() != ReiPan_RendererGetVsyncActive())
                return std::string(UiText("The graphics driver could not apply this setting."));
            return std::string(UiText("Synchronize presentation with the display refresh."));
        },
        [] { return ReiPan_RendererGetVsync() != 0; },
        [](bool enabled) { ReiPan_RendererSetVsync(enabled); }));
    rows.push_back(Choice(
        "Render resolution",
        Fixed("Use the window size, PS2 pixel density, or a multiple of the "
              "window size. All three follow the selected aspect ratio."),
        {"Match window", "Native PS2", "Window scale"},
        [] { return g_opt.pending_display.render_mode; },
        [](int mode) { g_opt.pending_display.render_mode = mode; }));
    rows.push_back(When(
        Slider("Resolution scale",
               [] {
                   int width = 0;
                   int height = 0;
                   ReiPan_RendererGetRenderSize(&width, &height);
                   char text[96];
                   SDL_snprintf(text, sizeof(text),
                                UiText("The multiplier for the mode above. The game "
                                       "is drawn at %dx%d now."),
                                width, height);
                   return std::string(text);
               },
               0.25f, 4.0f, 0.25f,
               [] { return g_opt.pending_display.render_scale; },
               [](float scale) { g_opt.pending_display.render_scale = scale; },
               Format("%.2fx")),
        [] { return g_opt.pending_display.render_mode != REIPAN_RENDER_RES_MATCH_WINDOW; }));
    rows.push_back(ApplyDisplayRow(false));
    rows.push_back(Choice(
        "Upscaling", Fixed("How a smaller picture is enlarged to the window."),
        {"Sharp", "Smooth"}, [] { return ReiPan_RendererGetUpscaleFilter(); },
        [](int filter) { ReiPan_RendererSetUpscaleFilter(filter); }));
    rows.push_back(Toggle(
        "Smooth sprites",
        Fixed("Bilinear filtering on text, sprites and effects. Off samples "
              "them as the PS2 did."),
        [] { return ReiPan_RendererGetSmooth2d() != 0; },
        [](bool on) { ReiPan_RendererSetSmooth2d(on ? 1 : 0); }));
    {
        Row msaa = Choice(
            "Anti-aliasing",
            Fixed("Multisampling smooths the edges of the world. Costly in "
                  "scenes full of effects, which read the frame back."),
            {"Off", "2x", "4x", "8x"},
            [] { return Log2(ReiPan_RendererGetMsaaSamples()); },
            [](int index) { ReiPan_RendererSetMsaaSamples(1 << index); });
        msaa.count_of = [] {
            return std::clamp(Log2(ReiPan_RendererGetMsaaMaxSamples()) + 1, 1, 4);
        };
        rows.push_back(std::move(msaa));
    }
    rows.push_back(Choice(
        "Texture filtering",
        Fixed("Anisotropic filtering keeps floors sharp at grazing angles. "
              "Close to free."),
        {"Off", "2x", "4x", "8x", "16x"},
        [] { return std::clamp(Log2(ReiPan_RendererGetAnisotropy()), 0, 4); },
        [](int index) { ReiPan_RendererSetAnisotropy(1 << index); }));

    rows.push_back(Heading("Motion"));
    {
        Row extra = Choice(
            "Extra frames",
            Fixed("Frames shown between the game's own, the camera moved to "
                  "each one's moment. The game still runs at its own pace."),
            {"Off", "1 extra", "2 extra", "3 extra"},
            [] { return ReiPan_RendererGetExtraPresents(); },
            [](int extra) { ReiPan_RendererSetExtraPresents(extra); });
        extra.count_of = [] {
            return std::clamp(ReiPan_RendererGetMaxExtraPresents() + 1, 1, 4);
        };
        rows.push_back(std::move(extra));
    }
    rows.push_back(When(
        Toggle("Interpolate camera",
               Fixed("Move the camera between the game's frames. Off repeats "
                     "the same picture."),
               [] { return ReiPan_RendererGetPresentInterpolation() != 0; },
               [](bool on) { ReiPan_RendererSetPresentInterpolation(on ? 1 : 0); }),
        Smoothing));
    rows.push_back(When(
        Toggle("Interpolate motion",
               Fixed("Move characters and objects between the game's frames "
                     "too, not only the camera."),
               [] { return ReiPan_RendererGetGeometryInterpolation() != 0; },
               [](bool on) { ReiPan_RendererSetGeometryInterpolation(on ? 1 : 0); }),
        [] { return Smoothing() && ReiPan_RendererGetPresentInterpolation() != 0; }));

    rows.push_back(Heading("Lighting and effects"));
    rows.push_back(Choice(
        "Lighting",
        Fixed("Vertex lights every vertex on the CPU, as the PS2 did. The "
              "per-pixel modes light spotlights, or everything, per pixel."),
        {"Vertex (PS2)", "Per-pixel spotlights", "Per-pixel, all lights"},
        [] { return ReiPan_RendererGetLightingMode(); },
        [](int mode) { ReiPan_RendererSetLightingMode(mode); }));
    rows.push_back(Choice(
        "Shadows", Fixed("Hard is the PS2's one-tap edge; soft averages it."),
        {"Hard (PS2)", "Soft"}, [] { return ReiPan_RendererGetShadowFilter(); },
        [](int filter) { ReiPan_RendererSetShadowFilter(filter); }));
    rows.push_back(Choice(
        "Film grain",
        Fixed("The grain over the picture: off, the PS2's sheet at its own "
              "size, or one grain per screen pixel."),
        {"Off", "PS2", "Native resolution"},
        [] { return ReiPan_RendererGetFilmGrain(); },
        [](int mode) { ReiPan_RendererSetFilmGrain(mode); }));
    rows.push_back(Slider(
        "Cut-out sharpening",
        Fixed("Restores the crisp alpha edge on foliage, fences and hair "
              "when the picture is drawn above the PS2's size."),
        0.0f, 1.0f, 0.05f, [] { return ReiPan_RendererGetAlphaSharpen(); },
        [](float value) { ReiPan_RendererSetAlphaSharpen(value); },
        Format("%.2f")));
    rows.push_back(Slider(
        "Cut-out threshold",
        Fixed("Discards any texel fainter than this. A blunter tool; 0 is "
              "off."),
        0.0f, 1.0f, 0.05f, [] { return ReiPan_RendererGetAlphaCutoff(); },
        [](float value) { ReiPan_RendererSetAlphaCutoff(value); },
        Format("%.2f")));

    rows.push_back(Heading("Viewfinder surround"));
    rows.push_back(Toggle(
        "Surround",
        Fixed("Treat the world beyond the PS2's 640x448 while the Camera "
              "Obscura is raised -- a port addition. Nothing to treat in a "
              "4:3 window."),
        FinderOn, [](bool on) {
            int enable = 0;
            float values[4] = {};
            GetFinder(&enable, values);
            ReiPan_RendererSetFinderMask(on ? 1 : 0, values[0], values[1],
                                         values[2], values[3]);
        }));
    static const char *const kFinderNames[] = {"Blur", "Darken", "Indigo",
                                               "Frame size"};
    static const char *const kFinderHelp[] = {
        "How far out of focus the surround falls.",
        "How dark it is; full with no blur is plain black.",
        "How far it drains toward ink indigo and a cold, moonlit blue-white.",
        "1.00 is the original frame; smaller covers part of the picture."};
    for (int i = 0; i < 4; i++)
    {
        const bool frame = i == 3;
        rows.push_back(When(
            Slider(kFinderNames[i], Fixed(kFinderHelp[i]),
                   frame ? 0.25f : 0.0f, frame ? 2.0f : 1.0f, 0.05f,
                   [i] {
                       int enable = 0;
                       float values[4] = {};
                       GetFinder(&enable, values);
                       return values[i];
                   },
                   [i](float value) { SetFinderValue(i, value); },
                   Format("%.2f")),
            FinderOn));
    }
    rows.push_back(Heading(""));
    rows.push_back(RestorePageDefaults([] {
        const auto &d = ReiPan_ConfigGetDefaults()->renderer;
        g_opt.pending_display.render_mode = d.render_mode;
        g_opt.pending_display.render_scale = d.render_scale;
        PreviewDisplay(false, [] {
            const auto &defaults = ReiPan_ConfigGetDefaults()->renderer;
            ReiPan_RendererSetBackend(defaults.backend);
            ReiPan_RendererSetVsync(defaults.vsync);
            ReiPan_RendererSetUpscaleFilter(defaults.upscale_filter);
            ReiPan_RendererSetSmooth2d(defaults.smooth_2d);
            ReiPan_RendererSetMsaaSamples(defaults.msaa_samples);
            ReiPan_RendererSetAnisotropy(defaults.anisotropy);
            ReiPan_RendererSetExtraPresents(defaults.extra_presents);
            ReiPan_RendererSetPresentInterpolation(defaults.interpolate_presents);
            ReiPan_RendererSetGeometryInterpolation(defaults.interpolate_geometry);
            ReiPan_RendererSetLightingMode(defaults.lighting_mode);
            ReiPan_RendererSetShadowFilter(defaults.shadow_filter);
            ReiPan_RendererSetFilmGrain(defaults.film_grain);
            ReiPan_RendererSetAlphaSharpen(defaults.alpha_sharpen);
            ReiPan_RendererSetAlphaCutoff(defaults.alpha_cutoff);
            ReiPan_RendererSetFinderMask(defaults.finder_mask, defaults.finder_mask_blur,
                                         defaults.finder_mask_darken, defaults.finder_mask_tint,
                                         defaults.finder_mask_scale);
            ReiPan_ConfigCaptureAndSave();
        });
    }));
    return page;
}

/* The mouse in play (io/reipan_game_mouse.h); the overlay's settle-and-save
 * writes reipan.ini. */
ReiPan_GameMouseSettings MouseSettings()
{
    ReiPan_GameMouseSettings s;
    ReiPan_GameMouseGetSettings(&s);
    return s;
}

void EditMouse(const std::function<void(ReiPan_GameMouseSettings &)> &edit)
{
    ReiPan_GameMouseSettings s = MouseSettings();
    edit(s);
    ReiPan_GameMouseSetSettings(&s);
}

/* A gamepad's gyro (io/reipan_gyro.h), saved the same way. */
ReiPan_GyroSettings GyroSettings()
{
    ReiPan_GyroSettings s;
    ReiPan_GyroGetSettings(&s);
    return s;
}

void EditGyro(const std::function<void(ReiPan_GyroSettings &)> &edit)
{
    ReiPan_GyroSettings s = GyroSettings();
    edit(s);
    ReiPan_GyroSetSettings(&s);
}

bool GyroOn()
{
    return GyroSettings().look != 0;
}

std::string GyroHelp()
{
    ReiPan_GyroStatus status;
    ReiPan_GyroGetStatus(&status);
    std::string text = UiText("Aim the raised Camera Obscura by moving the "
                              "controller, alongside the stick. ");
    if (status.has_gamepad == 0)
    {
        text += UiText("No controller is connected.");
    }
    else if (status.has_gyro == 0)
    {
        text += UiText("This controller has no gyro.");
    }
    else if (status.active != 0 && status.calibration < 1.0f)
    {
        text += UiText("Learning its drift: set it down and keep it still.");
    }
    else
    {
        text += UiText("Its drift is learned whenever it lies still.");
    }
    return text;
}

/* The controller's motors (io/reipan_haptics.h), saved the same way.  The
 * game's Vibration, on the Game page, is the switch for all of them. */
ReiPan_HapticsSettings RumbleSettings()
{
    ReiPan_HapticsSettings s;
    ReiPan_HapticsGetSettings(&s);
    return s;
}

void EditRumble(const std::function<void(ReiPan_HapticsSettings &)> &edit)
{
    ReiPan_HapticsSettings s = RumbleSettings();
    edit(s);
    ReiPan_HapticsSetSettings(&s);
}

bool RumbleOn()
{
    return GameOptions().vibration != 0;
}

bool TriggerRumbleOn()
{
    return RumbleOn() && RumbleSettings().triggers != 0;
}

std::string RumbleHelp()
{
    if (!RumbleOn())
    {
        return "Vibration is off on the Game page.";
    }
    return "How hard the controller shakes. 100% is as hard as the game asks.";
}

std::string TriggerRumbleHelp()
{
    ReiPan_HapticsStatus status;
    ReiPan_HapticsGetStatus(&status);
    std::string text = UiText("Feel heartbeats, blows, a ghost's grip, thunder and the "
                              "cutscenes in the triggers as well. ");
    if (!RumbleOn())
    {
        text += UiText("Vibration is off on the Game page.");
    }
    else if (status.has_gamepad == 0)
    {
        text += UiText("No controller is connected.");
    }
    else if (status.triggers == REIPAN_TRIGGERS_SEARCHING)
    {
        text += UiText("Looking for this controller's trigger motors: press a button "
                       "on it.");
    }
    else if (RumbleSettings().triggers == 0)
    {
        text += UiText("For a controller with motors behind its triggers: Xbox One "
                       "and later.");
    }
    else if (status.triggers == REIPAN_TRIGGERS_NONE)
    {
        text += UiText("This controller has no motors there.");
    }
    else
    {
        text += UiText("On for this controller.");
    }
    return text;
}

/* The game's Game Play and Controller screens (phases 22 and 23), and the
 * port's bindings. */
Page ControlsPage()
{
    Page page{"controls", "Controls", {}};
    std::vector<Row> &rows = page.rows;

    rows.push_back(Choice(
        "Movement direction",
        Fixed("Choose the movement reference for fixed camera angles. "
              "Over-the-shoulder movement follows the camera."),
        {"Fixed camera direction", "Character direction"},
        [] { return GameOptions().b11 != 0 ? 1 : 0; },
        [](int value) { GameOptions().b11 = (u_char)value; }));
    rows.push_back(Choice(
        "Viewfinder D-pad",
        Fixed("In Aim or Walk, hold LT/L2 and press left/right to change film. "
              "The mouse wheel works in all layouts. Stop moving to shoot in Walk."),
        {"D-pad aims", "D-pad walks", "D-pad up/down changes film"},
        [] { return reipan_config.finder_dpad_mode; },
        [](int value) { reipan_config.finder_dpad_mode = value; }));
    rows.push_back(Choice(
        "Point of view", Fixed("Which way up and down turn the Camera Obscura."),
        {"Normal", "Reverse"}, [] { return GameOptions().b09 != 0 ? 1 : 0; },
        [](int value) { GameOptions().b09 = (u_char)value; }));
    rows.push_back(Choice(
        "Analog stick",
        Fixed("With the Camera Obscura raised: which stick aims it and which walks. "
              "Without it, the left stick always walks."),
        {"Left aims, right walks", "Right aims, left walks"},
        [] { return GameOptions().b13 != 0 ? 1 : 0; },
        [](int value) { GameOptions().b13 = (u_char)value; }));
    rows.push_back(Choice(
        "Button layout", ButtonLayoutHelp,
        {"Type A", "Type B", "Type C", "Type D"},
        [] { return std::clamp((int)GameOptions().pad_cfg, 0, 3); },
        [](int value) {
            GameOptions().pad_cfg = (signed char)value;
            reipan_config.pad_cfg = value;
            ReiPan_ConfigSave();
        }));

    auto deadzone = [](const char *label, int *setting) {
        Row row = Slider(label, Fixed("Ignore stick drift near the center. 0% keeps the original response."),
                         0.0f, REIPAN_STICK_DEADZONE_MAX, 1.0f,
                         [setting] { return (float)*setting; },
                         [setting](float value) { *setting = (int)std::lround(value); },
                         Percent(1.0f));
        row.input_setting = true;
        return row;
    };
    rows.push_back(deadzone("Left stick deadzone", &reipan_config.left_stick_deadzone));
    rows.push_back(deadzone("Right stick deadzone", &reipan_config.right_stick_deadzone));

    rows.push_back(Heading("Mouse"));
    rows.push_back(Toggle(
        "Mouse look",
        Fixed("The mouse turns the over-the-shoulder camera and aims the "
              "Camera Obscura. The pointer is captured while it does and free "
              "in every menu, and while the overlay's bar is up: F1 hides it."),
        [] { return MouseSettings().look != 0; },
        [](bool on) {
            EditMouse([on](ReiPan_GameMouseSettings &s) { s.look = on ? 1 : 0; });
        }));
    rows.push_back(When(
        Slider("Mouse sensitivity", Fixed("How far the mouse turns."), 0.25f,
               4.0f, 0.05f, [] { return MouseSettings().sensitivity; },
               [](float value) {
                   EditMouse([value](ReiPan_GameMouseSettings &s) {
                       s.sensitivity = value;
                   });
               },
               Format("%.2fx")),
        [] { return MouseSettings().look != 0; }));
    rows.push_back(Choice(
        "Camera Obscura button",
        Fixed("The mouse button that raises the Camera Obscura (right, unless "
              "the overlay's Settings > Controls > Mouse moves it): held to "
              "keep it up, or clicked once to raise it and again to lower it."),
        {"Hold", "Toggle"},
        [] { return MouseSettings().camera_toggle != 0 ? 1 : 0; },
        [](int value) {
            EditMouse([value](ReiPan_GameMouseSettings &s) {
                s.camera_toggle = value != 0 ? 1 : 0;
            });
        }));

    rows.push_back(Heading("Gyro"));
    rows.push_back(Toggle(
        "Gyro aiming", GyroHelp, GyroOn, [](bool on) {
            EditGyro([on](ReiPan_GyroSettings &s) { s.look = on ? 1 : 0; });
        }));
    /* Sensitivities span two orders of magnitude, so each step multiplies. */
    Row gyro_sensitivity = When(
        Slider("Gyro sensitivity",
               Fixed("1.00x turns the view as far as the controller turns."),
               REIPAN_GYRO_SENSITIVITY_MIN, REIPAN_GYRO_SENSITIVITY_MAX, 1.1f,
               [] { return GyroSettings().sensitivity; },
               [](float value) {
                   EditGyro([value](ReiPan_GyroSettings &s) {
                       s.sensitivity = value;
                   });
               },
               Format("%.2fx")),
        GyroOn);
    gyro_sensitivity.logarithmic = true;
    rows.push_back(std::move(gyro_sensitivity));
    rows.push_back(When(
        Choice("Turn with",
               Fixed("Yaw: point the controller left and right. Roll: tip it "
                     "sideways like a wheel."),
               {"Yaw", "Roll"}, [] { return GyroSettings().turn; },
               [](int value) {
                   EditGyro([value](ReiPan_GyroSettings &s) { s.turn = value; });
               }),
        GyroOn));
    rows.push_back(When(
        Toggle("Invert gyro X", Fixed("Swap left and right."),
               [] { return GyroSettings().invert_x != 0; },
               [](bool on) {
                   EditGyro([on](ReiPan_GyroSettings &s) {
                       s.invert_x = on ? 1 : 0;
                   });
               }),
        GyroOn));
    rows.push_back(When(
        Toggle("Invert gyro Y", Fixed("Swap up and down."),
               [] { return GyroSettings().invert_y != 0; },
               [](bool on) {
                   EditGyro([on](ReiPan_GyroSettings &s) {
                       s.invert_y = on ? 1 : 0;
                   });
               }),
        GyroOn));
    rows.push_back(When(
        Action("Recalibrate gyro",
               Fixed("Forget the learned drift; set the controller down and "
                     "keep it still to learn it again."),
               "Recalibrate", [] { ReiPan_GyroRecalibrate(); }),
        GyroOn));
    rows.push_back(Heading("Rumble"));
    rows.push_back(When(
        Slider("Rumble strength", RumbleHelp, 0.0f, 1.0f, 0.05f,
               [] { return RumbleSettings().strength; },
               [](float value) {
                   EditRumble([value](ReiPan_HapticsSettings &s) {
                       s.strength = value;
                   });
               },
               Percent(100.0f)),
        RumbleOn));
    rows.push_back(When(
        Toggle("Trigger rumble", TriggerRumbleHelp,
               [] { return RumbleSettings().triggers != 0; },
               [](bool on) {
                   EditRumble([on](ReiPan_HapticsSettings &s) {
                       s.triggers = on ? 1 : 0;
                   });
               }),
        RumbleOn));
    rows.push_back(When(
        Slider("Trigger strength",
               Fixed("The triggers alone, on top of the rumble strength."), 0.0f,
               1.0f, 0.05f, [] { return RumbleSettings().trigger_strength; },
               [](float value) {
                   EditRumble([value](ReiPan_HapticsSettings &s) {
                       s.trigger_strength = value;
                   });
               },
               Percent(100.0f)),
        TriggerRumbleOn));
    rows.push_back(When(
        Toggle("Camera Obscura rumble",
               Fixed("Feel the shutter, the charge and a shutter chance in the "
                     "triggers. The original does not shake for these."),
               [] { return RumbleSettings().camera != 0; },
               [](bool on) {
                   EditRumble([on](ReiPan_HapticsSettings &s) {
                       s.camera = on ? 1 : 0;
                   });
               }),
        TriggerRumbleOn));
    rows.push_back(When(
        Action("Test rumble",
               Fixed("Each motor in turn: the left grip, the right grip, and "
                     "with trigger rumble the left and right triggers."),
               "Test", [] { ReiPan_HapticsTest(); }),
        RumbleOn));
    rows.push_back(Heading("Bindings"));
    Row reset = When(
        Action("Reset all bindings",
               Fixed("Every key, mouse button and controller button back to "
                     "the defaults."),
               "Reset", [] {
                   g_opt.confirm.Open("Reset every binding to its default?", "",
                                      [] {
                                          ReiPan_InputResetBindings();
                                          ReiPanUi::NoteSettingsChanged();
                                      });
               }),
        [] { return ReiPan_InputBindingsAreDefault() == 0; });
    rows.push_back(std::move(reset));
    rows.push_back(Heading(""));
    rows.push_back(RestorePageDefaults([] {
        OPTION_WRK defaults{};
        OptionInit(&defaults);
        GameOptions().b09 = defaults.now.b09;
        GameOptions().b11 = defaults.now.b11;
        GameOptions().b12 = defaults.now.b12;
        GameOptions().b13 = defaults.now.b13;
        GameOptions().pad_cfg = defaults.now.pad_cfg;
        reipan_config.pad_cfg = ReiPan_ConfigGetDefaults()->pad_cfg;

        const auto &config = *ReiPan_ConfigGetDefaults();
        reipan_config.finder_dpad_mode = config.finder_dpad_mode;
        reipan_config.left_stick_deadzone = config.left_stick_deadzone;
        reipan_config.right_stick_deadzone = config.right_stick_deadzone;
        EditMouse([&config](ReiPan_GameMouseSettings &s) {
            s.look = config.mouse.look;
            s.sensitivity = config.mouse.sensitivity;
            s.camera_toggle = config.mouse.camera_toggle;
        });
        EditGyro([](ReiPan_GyroSettings &s) { ReiPan_GyroDefaults(&s); });
        EditRumble([](ReiPan_HapticsSettings &s) { ReiPan_HapticsDefaults(&s); });
        ReiPan_ConfigCaptureAndSave();
    }));
    return page;
}

/* ---------------------------------------------------------------------------
 *  Bindings -- the overlay's Settings > Controls window, as rows.
 *
 *  The game's 16 buttons and its sticks' four axes are all it reads
 *  (io/reipan_input.h), so a binding changed here moves that control
 *  everywhere at once: play, the game's menus and its raw pad tests alike.
 *  A row is one of them, with a cell for the keyboard and one for the
 *  controller.  Choosing a cell waits for the key, the button or trigger, or
 *  the stick, taken from raw events before the backend makes
 *  menu keys of them.  Escape gives up and Backspace leaves the cell unbound,
 *  as in the overlay; Delete or Square on a cell clears it too.  A source two
 *  controls answer to is allowed -- both fire -- and is pointed out, because
 *  it is almost always a mistake.
 * ------------------------------------------------------------------------ */

/* Half a stick's or a trigger's travel before a push counts as the one being
 * waited for, so a stick resting off-centre or a trigger brushed on the way
 * to a button does not bind itself; and where it counts as let go. */
constexpr int kCaptureTravel = 16000;
constexpr int kReleaseTravel = 8000;
/* How long after its last notch a bound flick of the wheel counts as over. */
constexpr Uint64 kWheelRestMs = 250;
/* The threshold the input layer gives an axis source by default
 * (REIPAN_TRIGGER_THRESHOLD), so the settings file need not spell it out. */
constexpr int kAxisThreshold = 8000;
constexpr int kMaxRampFrames = 30;

/* What an unbound cell shows: an em dash. */
constexpr const char *kUnbound = "\xE2\x80\x94";

/* The game's buttons, by reipan_input's index, as the DUALSHOCK names them. */
const char *const kButtonNames[REIPAN_PAD_BUTTON_COUNT] = {
    "D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right",
    "Triangle", "Cross",      "Square",     "Circle",
    "L1",       "L2",         "R1",         "R2",
    "START",    "SELECT",     "L3",         "R3",
};

/* ---- names --------------------------------------------------------------- */

/* The key on the player's own layout -- a scancode is a place on the
 * keyboard, and the binding stays there whatever the layout prints on it. */
std::string KeyText(int scancode)
{
    const SDL_Keycode key =
        SDL_GetKeyFromScancode((SDL_Scancode)scancode, SDL_KMOD_NONE, false);
    std::string name = key != SDLK_UNKNOWN ? SDL_GetKeyName(key) : "";
    if (name.empty())
    {
        const char *code_name = SDL_GetScancodeName((SDL_Scancode)scancode);
        name = code_name != nullptr ? code_name : "";
    }
    return name.empty() ? "Key " + std::to_string(scancode) : name;
}

/* One way of a stick, or a trigger. */
std::string PadAxisText(int axis, int dir)
{
    const bool back = dir < 0;
    switch (axis)
    {
    case SDL_GAMEPAD_AXIS_LEFTX: return back ? "Left stick left" : "Left stick right";
    case SDL_GAMEPAD_AXIS_LEFTY: return back ? "Left stick up" : "Left stick down";
    case SDL_GAMEPAD_AXIS_RIGHTX: return back ? "Right stick left" : "Right stick right";
    case SDL_GAMEPAD_AXIS_RIGHTY: return back ? "Right stick up" : "Right stick down";
    case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: return ReiPan_InputGamepadUsesPlayStationPrompts() ? "L2" : "LT";
    case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: return ReiPan_InputGamepadUsesPlayStationPrompts() ? "R2" : "RT";
    default:
    {
        const char *name = SDL_GetGamepadStringForAxis((SDL_GamepadAxis)axis);
        return (name != nullptr ? std::string(name) : "Axis " + std::to_string(axis)) +
               (back ? " -" : " +");
    }
    }
}

std::string MouseButtonText(int button)
{
    switch (button)
    {
    case SDL_BUTTON_LEFT: return "Left click";
    case SDL_BUTTON_RIGHT: return "Right click";
    case SDL_BUTTON_MIDDLE: return "Middle click";
    case SDL_BUTTON_X1: return "Mouse 4";
    case SDL_BUTTON_X2: return "Mouse 5";
    default: return "Mouse " + std::to_string(button);
    }
}

std::string MouseWheelText(int direction)
{
    switch (direction)
    {
    case REIPAN_WHEEL_UP: return "Wheel up";
    case REIPAN_WHEEL_DOWN: return "Wheel down";
    case REIPAN_WHEEL_LEFT: return "Wheel left";
    default: return "Wheel right";
    }
}

std::string SourceText(const ReiPan_InputSource &src)
{
    switch (src.kind)
    {
    case REIPAN_SRC_KEY: return std::string(Translate(KeyText(src.code)));
    case REIPAN_SRC_MOUSE_BUTTON: return std::string(Translate(MouseButtonText(src.code)));
    case REIPAN_SRC_MOUSE_WHEEL: return std::string(Translate(MouseWheelText(src.code)));
    case REIPAN_SRC_PAD_BUTTON: return ReiPanRml::PadButtonName((SDL_GamepadButton)src.code);
    case REIPAN_SRC_PAD_AXIS: return std::string(Translate(PadAxisText(src.code, src.dir)));
    default: return "";
    }
}

/* ---- what a cell holds --------------------------------------------------- */

bool IsKeyboard(const ReiPan_InputSource &src)
{
    return src.kind == REIPAN_SRC_KEY || src.kind == REIPAN_SRC_MOUSE_BUTTON ||
           src.kind == REIPAN_SRC_MOUSE_WHEEL;
}

bool IsController(const ReiPan_InputSource &src)
{
    return src.kind == REIPAN_SRC_PAD_BUTTON || src.kind == REIPAN_SRC_PAD_AXIS;
}

bool InCell(const ReiPan_InputSource &src, int cell)
{
    return cell == kCellKeyboard ? IsKeyboard(src) : IsController(src);
}

bool IsStick(const Row &row)
{
    return row.bind_stick >= 0;
}

/* The half of a stick's analog axis that pushes it toward `side`: the axis
 * is read through the binding's sign (ReiPan_InputStickValue). */
ReiPan_InputSource AnalogHalf(const ReiPan_InputSource &analog, int side)
{
    ReiPan_InputSource half = analog;
    half.dir = side * (analog.dir < 0 ? -1 : 1);
    return half;
}

/* A stick direction's keyboard cell is its digital source when that is a
 * key; its controller cell is its half of the analog axis, and the digital
 * source when that is a pad's. */
std::vector<ReiPan_InputSource> CellSources(const Row &row, int cell)
{
    std::vector<ReiPan_InputSource> sources;
    if (!IsStick(row))
    {
        ReiPan_InputButtonBinding binding;
        if (ReiPan_InputGetButtonBinding(row.bind_button, &binding))
        {
            for (const ReiPan_InputSource &src : binding.src)
            {
                if (InCell(src, cell))
                {
                    sources.push_back(src);
                }
            }
        }
        return sources;
    }

    ReiPan_InputStickBinding binding;
    if (ReiPan_InputGetStickBinding(row.bind_stick, &binding))
    {
        if (cell == kCellController && binding.analog.kind == REIPAN_SRC_PAD_AXIS)
        {
            sources.push_back(AnalogHalf(binding.analog, row.bind_side));
        }
        const ReiPan_InputSource &digital =
            row.bind_side < 0 ? binding.neg : binding.pos;
        if (InCell(digital, cell))
        {
            sources.push_back(digital);
        }
    }
    return sources;
}

std::string CellText(const Row &row, int cell)
{
    std::string text;
    for (const ReiPan_InputSource &src : CellSources(row, cell))
    {
        if (!text.empty())
        {
            text += " / ";
        }
        text += SourceText(src);
    }
    return text;
}

int OwnerOf(const Row &row)
{
    return IsStick(row) ? 100 + row.bind_stick * 2 + (row.bind_side > 0 ? 1 : 0)
                        : row.bind_button;
}

bool SameSource(const ReiPan_InputSource &a, const ReiPan_InputSource &b)
{
    return a.kind != REIPAN_SRC_NONE && a.kind == b.kind && a.code == b.code &&
           (a.kind != REIPAN_SRC_PAD_AXIS || (a.dir < 0) == (b.dir < 0));
}

/* What every binding row answers to, gathered once a frame. */
void RefreshBindingState()
{
    g_opt.uses.clear();
    for (const Page &page : g_opt.pages)
    {
        for (const Row &row : page.rows)
        {
            if (row.kind != RowKind::Binding)
            {
                continue;
            }
            for (int cell = 0; cell < kCellCount; cell++)
            {
                for (const ReiPan_InputSource &src : CellSources(row, cell))
                {
                    g_opt.uses.push_back({OwnerOf(row), row.full_label, src});
                }
            }
        }
    }
}

/* A source in this cell that another control answers to as well: false, or
 * true with the source's name and the other control's. */
bool FindShared(const Row &row, int cell, std::string *source, std::string *other)
{
    const int owner = OwnerOf(row);
    for (const ReiPan_InputSource &src : CellSources(row, cell))
    {
        for (const Use &use : g_opt.uses)
        {
            if (use.owner != owner && SameSource(use.src, src))
            {
                if (source != nullptr)
                {
                    *source = SourceText(src);
                }
                if (other != nullptr)
                {
                    *other = use.label;
                }
                return true;
            }
        }
    }
    return false;
}

/* ---- changing a cell ----------------------------------------------------- */

bool CanBindCell(const Row &row, int cell)
{
    if (IsStick(row))
    {
        ReiPan_InputStickBinding binding;
        if (!ReiPan_InputGetStickBinding(row.bind_stick, &binding))
            return false;
        return cell == kCellController || !IsController(row.bind_side < 0 ? binding.neg : binding.pos);
    }
    ReiPan_InputButtonBinding binding;
    if (!ReiPan_InputGetButtonBinding(row.bind_button, &binding))
        return false;
    for (const auto &source : binding.src)
    {
        if (source.kind == REIPAN_SRC_NONE || InCell(source, cell))
            return true;
    }
    return false;
}

/* `src` in place of what the cell holds, or null to leave it unbound. */
void SetCell(const Row &row, int cell, const ReiPan_InputSource *src)
{
    if (!IsStick(row))
    {
        ReiPan_InputButtonBinding binding;
        if (!ReiPan_InputGetButtonBinding(row.bind_button, &binding))
        {
            return;
        }
        /* The new source takes the first slot the cell's old ones had, so a
         * key put back where it was leaves the binding as it was. */
        int slot = -1;
        for (int s = 0; s < REIPAN_INPUT_MAX_SOURCES; s++)
        {
            if (InCell(binding.src[s], cell))
            {
                if (slot < 0)
                {
                    slot = s;
                }
                binding.src[s] = ReiPan_InputSource{};
            }
        }
        if (src != nullptr)
        {
            for (int s = 0; slot < 0 && s < REIPAN_INPUT_MAX_SOURCES; s++)
            {
                if (binding.src[s].kind == REIPAN_SRC_NONE)
                {
                    slot = s;
                }
            }
            if (slot < 0)
                return;
            binding.src[slot] = *src;
        }
        ReiPan_InputSetButtonBinding(row.bind_button, &binding);
    }
    else
    {
        ReiPan_InputStickBinding binding;
        if (!ReiPan_InputGetStickBinding(row.bind_stick, &binding))
        {
            return;
        }
        ReiPan_InputSource &digital = row.bind_side < 0 ? binding.neg : binding.pos;
        if (cell == kCellKeyboard)
        {
            if (IsController(digital))
                return;
            digital = src != nullptr ? *src : ReiPan_InputSource{};
        }
        else
        {
            binding.analog = src != nullptr ? *src : ReiPan_InputSource{};
            if (IsController(digital))
                digital = ReiPan_InputSource{};
            // A new analog axis replaces both halves, including legacy pad buttons.
            ReiPan_InputSource &opposite = row.bind_side < 0 ? binding.pos : binding.neg;
            if (src != nullptr && IsController(opposite))
                opposite = ReiPan_InputSource{};
        }
        ReiPan_InputSetStickBinding(row.bind_stick, &binding);
    }
    /* reipan_input owns the bindings, so the save has to be told. */
    ReiPanUi::NoteSettingsChanged();
}

void ClearCell(const Row &row, int cell)
{
    SetCell(row, cell, nullptr);
    ReiPanRmlCommon::PlayCancel();
}

/* ---- waiting for the key, the button or the stick ------------------------ */

Row *CaptureRow()
{
    const RowRef ref = g_opt.capture.row;
    if (!g_opt.capture.active || ref.page < 0 || ref.page >= (int)g_opt.pages.size() ||
        ref.row < 0 || ref.row >= (int)g_opt.pages[ref.page].rows.size())
    {
        return nullptr;
    }
    return &g_opt.pages[ref.page].rows[ref.row];
}

bool Capturing(const Row &row, int cell)
{
    return CaptureRow() == &row && g_opt.capture.cell == cell;
}

std::string WaitingText(const Row &row, int cell)
{
    if (cell == kCellKeyboard)
    {
        return "Press a key or click...";
    }
    return IsStick(row) ? "Push a stick..." : "Press a button...";
}

void BeginCapture(Row &row, int cell)
{
    const auto found = g_opt.row_of.find(row.element);
    if (found == g_opt.row_of.end())
    {
        return;
    }
    row.cell = cell;
    if (!CanBindCell(row, cell))
    {
        ReiPanRmlCommon::PlayCancel();
        return;
    }
    g_opt.capture.active = true;
    g_opt.capture.row = found->second;
    g_opt.capture.cell = cell;
    g_opt.capture_deadline = SDL_GetTicks() + 5000;
    g_opt.capture_label->SetInnerRML(ReiPanRmlCommon::Escape(Translate(row.full_label)));
    g_opt.capture_note->SetInnerRML(ReiPanRmlCommon::Escape(Translate(WaitingText(row, cell))));
    g_opt.capture_dialog->SetClass("hidden", false);
    g_opt.held = Held();
    /* From here the raw events are the capture's, so nothing the pad was
     * holding may go on repeating. */
    ReiPanRml::ForgetHeldInput();
    ReiPanRmlCommon::PlayDecide();
}

void CancelCapture()
{
    g_opt.capture = Capture();
    if (g_opt.capture_dialog != nullptr)
        g_opt.capture_dialog->SetClass("hidden", true);
}

/* The capture is over -- bound, cleared or given up -- and the press that
 * ended it stays away from the menu until it is let go. */
void EndCapture(int held_kind, int held_code)
{
    CancelCapture();
    g_opt.held.kind = held_kind;
    g_opt.held.code = held_code;
    g_opt.held.until = SDL_GetTicks() + kWheelRestMs;
}

void Bind(const Row &row, int cell, const ReiPan_InputSource &src)
{
    SetCell(row, cell, &src);
    ReiPanRmlCommon::PlayDecide();
}

/* The pointer is on the capture window, whose Clear / Cancel choices stay
 * clickable while a cell waits. */
bool PointerOnCaptureDialog()
{
    if (g_opt.capture_dialog == nullptr)
    {
        return false;
    }
    Rml::Element *element =
        g_opt.context != nullptr ? g_opt.context->GetHoverElement() : nullptr;
    for (; element != nullptr; element = element->GetParentNode())
    {
        if (element == g_opt.capture_dialog)
        {
            return true;
        }
    }
    return false;
}

/* The way a wheel event turns, or 0 for less than half a notch -- a
 * touchpad's drift.  The finger's direction rather than the content's, as
 * reipan_input reads it. */
int WheelDirection(const SDL_MouseWheelEvent &wheel)
{
    const float sign = wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1.0f : 1.0f;
    const float x = wheel.x * sign;
    const float y = wheel.y * sign;
    if (std::fabs(y) >= std::fabs(x) && std::fabs(y) >= 0.5f)
    {
        return y > 0.0f ? REIPAN_WHEEL_UP : REIPAN_WHEEL_DOWN;
    }
    if (std::fabs(x) >= 0.5f)
    {
        return x > 0.0f ? REIPAN_WHEEL_RIGHT : REIPAN_WHEEL_LEFT;
    }
    return 0;
}

bool TakeCaptureEvent(const SDL_Event &event)
{
    Row *row = CaptureRow();
    if (row == nullptr)
    {
        CancelCapture();
        return false;
    }
    const int cell = g_opt.capture.cell;

    switch (event.type)
    {
    case SDL_EVENT_KEY_DOWN:
    {
        if (event.key.scancode == SDL_SCANCODE_RETURN && (event.key.mod & SDL_KMOD_ALT) != 0)
            return false;
        if (event.key.repeat || event.key.scancode == SDL_SCANCODE_UNKNOWN)
        {
            return true;
        }
        const int code = (int)event.key.scancode;
        if (event.key.scancode == SDL_SCANCODE_BACKSPACE)
        {
            ClearCell(*row, cell);
        }
        else if (event.key.scancode == SDL_SCANCODE_ESCAPE || cell != kCellKeyboard)
        {
            /* Escape, or any key where a controller's input is wanted. */
            ReiPanRmlCommon::PlayCancel();
        }
        else
        {
            Bind(*row, cell, ReiPan_InputSource{REIPAN_SRC_KEY, code, 0, 0});
        }
        EndCapture(REIPAN_SRC_KEY, code);
        return true;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    {
        const int button = event.gbutton.button;
        /* A button is the way out of waiting for a key or a stick -- a pad
         * user who wandered into one has no Escape. */
        if (cell == kCellKeyboard || IsStick(*row))
        {
            ReiPanRmlCommon::PlayCancel();
        }
        else
        {
            Bind(*row, cell, ReiPan_InputSource{REIPAN_SRC_PAD_BUTTON, button, 0, 0});
        }
        EndCapture(REIPAN_SRC_PAD_BUTTON, button);
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
    {
        const int axis = event.gaxis.axis;
        const int value = event.gaxis.value;
        const bool trigger = axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER ||
                             axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
        if (cell == kCellKeyboard || (IsStick(*row) && trigger) ||
            (value > -kCaptureTravel && value < kCaptureTravel))
        {
            return true;
        }
        const int sign = value < 0 ? -1 : 1;
        /* A stick direction takes the axis read so that the way it was pushed
         * is this direction; the other way follows. */
        const int dir = IsStick(*row) ? row->bind_side * sign : sign;
        Bind(*row, cell, ReiPan_InputSource{REIPAN_SRC_PAD_AXIS, axis, dir, kAxisThreshold});
        EndCapture(REIPAN_SRC_PAD_AXIS, axis);
        return true;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    {
        /* Any button binds, the left one too, except on the capture window's
         * own Clear / Cancel choices.  Where a controller's input is wanted --
         * and for a finger -- a click is the menu's, and gives up. */
        const int button = event.button.button;
        if (cell != kCellKeyboard || event.button.which == SDL_TOUCH_MOUSEID ||
            (button == SDL_BUTTON_LEFT && PointerOnCaptureDialog()))
        {
            return false;
        }
        if (button > SDL_BUTTON_X2)
        {
            return true; /* a sixth button has no name in reipan_input */
        }
        Bind(*row, cell, ReiPan_InputSource{REIPAN_SRC_MOUSE_BUTTON, button, 0, 0});
        EndCapture(REIPAN_SRC_MOUSE_BUTTON, button);
        return true;
    }
    case SDL_EVENT_MOUSE_WHEEL:
    {
        const int direction = WheelDirection(event.wheel);
        if (cell == kCellKeyboard && direction != 0 &&
            event.wheel.which != SDL_TOUCH_MOUSEID)
        {
            Bind(*row, cell,
                 ReiPan_InputSource{REIPAN_SRC_MOUSE_WHEEL, direction, 0, 0});
            EndCapture(REIPAN_SRC_MOUSE_WHEEL, direction);
        }
        return true;
    }
    case SDL_EVENT_KEY_UP:
    case SDL_EVENT_TEXT_INPUT:
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
        return true;
    default:
        return false;
    }
}

bool TakeHeldEvent(const SDL_Event &event)
{
    Held &held = g_opt.held;
    switch (held.kind)
    {
    case REIPAN_SRC_KEY:
        if ((event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) &&
            (int)event.key.scancode == held.code)
        {
            if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat)
            {
                held = Held(); /* pressed again: the menu's */
                return false;
            }
            if (event.type == SDL_EVENT_KEY_UP)
            {
                held = Held();
            }
            return true;
        }
        break;
    case REIPAN_SRC_PAD_BUTTON:
        if ((event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
             event.type == SDL_EVENT_GAMEPAD_BUTTON_UP) &&
            (int)event.gbutton.button == held.code)
        {
            held = Held();
            return event.type == SDL_EVENT_GAMEPAD_BUTTON_UP;
        }
        break;
    case REIPAN_SRC_PAD_AXIS:
        if (event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION &&
            (int)event.gaxis.axis == held.code)
        {
            /* The motion that lets go goes through, so the menu sees the
             * stick back in the middle. */
            if (event.gaxis.value > -kReleaseTravel && event.gaxis.value < kReleaseTravel)
            {
                held = Held();
                return false;
            }
            return true;
        }
        break;
    case REIPAN_SRC_MOUSE_BUTTON:
        if ((event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
             event.type == SDL_EVENT_MOUSE_BUTTON_UP) &&
            (int)event.button.button == held.code)
        {
            held = Held();
            return event.type == SDL_EVENT_MOUSE_BUTTON_UP;
        }
        break;
    case REIPAN_SRC_MOUSE_WHEEL:
        if (event.type == SDL_EVENT_MOUSE_WHEEL)
        {
            /* The rest of the flick would scroll the page. */
            const Uint64 now = SDL_GetTicks();
            if (now < held.until)
            {
                held.until = now + kWheelRestMs;
                return true;
            }
            held = Held();
        }
        break;
    default:
        break;
    }
    return false;
}

/* ---- showing it ---------------------------------------------------------- */

void RefreshBindingRow(Row &row)
{
    enum
    {
        kWaiting = 1,
        kCurrent = 2,
        kShared = 4,
        kUnboundCell = 8,
    };
    for (int cell = 0; cell < kCellCount; cell++)
    {
        Rml::Element *element = row.cells[cell];
        if (element == nullptr)
        {
            continue;
        }
        std::string text;
        int state = cell == row.cell ? kCurrent : 0;
        if (Capturing(row, cell))
        {
            text = Translate(WaitingText(row, cell));
            state |= kWaiting;
        }
        else
        {
            text = CellText(row, cell);
            if (text.empty())
            {
                text = CanBindCell(row, cell) ? kUnbound : UiText("No free slot");
                state |= kUnboundCell;
            }
            else if (FindShared(row, cell, nullptr, nullptr))
            {
                state |= kShared;
            }
        }
        if (text != row.shown_cells[cell])
        {
            element->SetInnerRML(ReiPanRmlCommon::Escape(text));
            row.shown_cells[cell] = text;
        }
        if (state != row.shown_cell_state[cell])
        {
            element->SetClass("waiting", (state & kWaiting) != 0);
            element->SetClass("current", (state & kCurrent) != 0);
            element->SetClass("shared", (state & kShared) != 0);
            element->SetClass("unbound", (state & kUnboundCell) != 0);
            row.shown_cell_state[cell] = state;
        }
    }
}

std::string BindingHelp(const Row &row)
{
    if (!CanBindCell(row, row.cell))
        return UiText("Clear a binding on the other device to free a slot.");
    std::string text(Translate(row.full_label));
    if (IsStick(row) && row.cell == kCellController)
    {
        text += UiText(" The opposite stick direction changes too.");
    }
    std::string source;
    std::string other;
    if (FindShared(row, row.cell, &source, &other))
    {
        char warning[256];
        SDL_snprintf(warning, sizeof(warning), UiText(" %s also triggers %s."),
                     source.c_str(), Translate(other).data());
        text += warning;
    }
    return text;
}

/* ---- the page ------------------------------------------------------------ */

/* A section's heading, naming the cells under it. */
Row Columns(const char *label)
{
    Row row = Heading(label);
    row.names = {"Keyboard / mouse", "Controller"};
    return row;
}

Row ButtonRow(const char *label, int button)
{
    Row row;
    row.kind = RowKind::Binding;
    row.label = label;
    row.full_label = kButtonNames[button];
    row.bind_button = button;
    return row;
}

Row StickRow(const char *label, const char *full_label, int stick, int side)
{
    Row row;
    row.kind = RowKind::Binding;
    row.label = label;
    row.full_label = full_label;
    row.bind_stick = stick;
    row.bind_side = side;
    return row;
}

/* The ramp of a stick's keys, X and Y alike (`stick` is its X). */
Row KeyRampRow(int stick, const char *help)
{
    Row row = Slider(
        "Key ramp", Fixed(help), 1.0f, (float)kMaxRampFrames, 1.0f,
        [stick] {
            ReiPan_InputStickBinding binding;
            return ReiPan_InputGetStickBinding(stick, &binding)
                       ? (float)binding.ramp_frames
                       : 1.0f;
        },
        [stick](float value) {
            const int frames = std::clamp((int)std::lround(value), 1, kMaxRampFrames);
            for (int axis : {stick, stick + 1})
            {
                ReiPan_InputStickBinding binding;
                if (ReiPan_InputGetStickBinding(axis, &binding))
                {
                    binding.ramp_frames = frames;
                    ReiPan_InputSetStickBinding(axis, &binding);
                }
            }
        },
        [](float value) {
            return value <= 1.0f ? std::string("Instant")
                                 : Printf(UiText("%.0f frames"), (double)value);
        });
    row.input_setting = true;
    return row;
}

/* Automatic, then every pad SDL sees, then a chosen one that is not plugged
 * in -- remembered all the same, and played with once it is. */
struct PadEntry
{
    std::string name;
    std::string guid;
};

std::vector<PadEntry> PadEntries()
{
    std::vector<PadEntry> entries = {{"Automatic", ""}};
    const char *preferred = ReiPan_InputGetPreferredGamepad();
    bool preferred_seen = preferred == nullptr || preferred[0] == '\0';
    const int count = ReiPan_InputGetGamepadCount();
    for (int i = 0; i < count; i++)
    {
        char name[128];
        char guid[REIPAN_GAMEPAD_GUID_LEN];
        if (!ReiPan_InputGetGamepadInfo(i, name, sizeof(name), guid, sizeof(guid)))
        {
            continue;
        }
        entries.push_back({name, guid});
        if (!preferred_seen && SDL_strcasecmp(guid, preferred) == 0)
        {
            preferred_seen = true;
        }
    }
    if (!preferred_seen)
    {
        entries.push_back({"Chosen (not connected)", preferred});
    }
    return entries;
}

std::string ControllerHelp()
{
    std::string text = UiText("The selected controller is preferred whenever connected. ");
    char name[128];
    char guid[REIPAN_GAMEPAD_GUID_LEN];
    if (ReiPan_InputGetActiveGamepad(name, sizeof(name), guid, sizeof(guid)))
    {
        text += std::string(UiText("Active controller: ")) + name;
    }
    else
    {
        text += UiText("No controller is connected.");
    }
    return text;
}

Row ControllerRow()
{
    Row row = Choice(
        "Controller", ControllerHelp, {},
        [] {
            const char *preferred = ReiPan_InputGetPreferredGamepad();
            if (preferred == nullptr || preferred[0] == '\0')
            {
                return 0;
            }
            const std::vector<PadEntry> entries = PadEntries();
            for (int i = 1; i < (int)entries.size(); i++)
            {
                if (SDL_strcasecmp(entries[i].guid.c_str(), preferred) == 0)
                {
                    return i;
                }
            }
            return 0;
        },
        [](int index) {
            const std::vector<PadEntry> entries = PadEntries();
            ReiPan_InputSetPreferredGamepad(
                index > 0 && index < (int)entries.size() ? entries[index].guid.c_str()
                                                         : nullptr);
        });
    row.count_of = [] { return (int)PadEntries().size(); };
    row.name_of = [](int index) {
        const std::vector<PadEntry> entries = PadEntries();
        return index >= 0 && index < (int)entries.size() ? entries[index].name
                                                         : std::string();
    };
    row.input_setting = true;
    return row;
}

Page BindingsPage()
{
    Page page{"bindings", "Bindings", {}};
    std::vector<Row> &rows = page.rows;

    rows.push_back(ControllerRow());

    /* The face buttons first, then the shoulders, the stick clicks and the
     * two in the middle. */
    rows.push_back(Columns("Buttons"));
    static const int kButtons[] = {5, 7, 6, 4, 8, 10, 9, 11, 14, 15, 12, 13};
    for (int button : kButtons)
    {
        rows.push_back(ButtonRow(kButtonNames[button], button));
    }

    rows.push_back(Columns("D-pad"));
    rows.push_back(ButtonRow("Up", 0));
    rows.push_back(ButtonRow("Down", 1));
    rows.push_back(ButtonRow("Left", 2));
    rows.push_back(ButtonRow("Right", 3));

    /* reipan_input's sticks: 0 / 1 the left's X / Y, 2 / 3 the right's. */
    rows.push_back(Columns("Left stick"));
    rows.push_back(StickRow("Up", "Left stick up", 1, -1));
    rows.push_back(StickRow("Down", "Left stick down", 1, 1));
    rows.push_back(StickRow("Left", "Left stick left", 0, -1));
    rows.push_back(StickRow("Right", "Left stick right", 0, 1));
    rows.push_back(KeyRampRow(
        0, "How long a held key takes to push the left stick all the way. "
           "Instant is what walking wants."));

    rows.push_back(Columns("Right stick"));
    rows.push_back(StickRow("Up", "Right stick up", 3, -1));
    rows.push_back(StickRow("Down", "Right stick down", 3, 1));
    rows.push_back(StickRow("Left", "Right stick left", 2, -1));
    rows.push_back(StickRow("Right", "Right stick right", 2, 1));
    rows.push_back(KeyRampRow(
        2, "How long a held key takes to push the right stick all the way, so "
           "aiming from the keyboard can be steered rather than all or "
           "nothing."));

    rows.push_back(Heading(""));
    rows.push_back(Action("Reset keyboard bindings", Fixed("Keep controller bindings."),
                          "Reset", [] {
        g_opt.confirm.Open("Reset keyboard bindings?", "", [] {
            ReiPan_InputResetKeyboardBindings();
            ReiPanUi::NoteSettingsChanged();
        });
    }));
    return page;
}

/* The over-the-shoulder camera (gameplay/reipan_over_shoulder.h).  Each row
 * reads and writes the camera's own settings; the overlay's settle-and-save
 * notices the change and writes reipan.ini. */
ReiPan_OverShoulderSettings CameraSettings()
{
    ReiPan_OverShoulderSettings s;
    ReiPan_OverShoulderGetSettings(&s);
    return s;
}

void EditCamera(const std::function<void(ReiPan_OverShoulderSettings &)> &edit)
{
    ReiPan_OverShoulderSettings s = CameraSettings();
    edit(s);
    ReiPan_OverShoulderSetSettings(&s);
}

bool CameraOn()
{
    return CameraSettings().enabled != 0;
}

bool ShoulderOn()
{
    const ReiPan_OverShoulderSettings s = CameraSettings();
    return s.enabled != 0 && s.first_person == 0;
}

bool FirstPersonOn()
{
    const ReiPan_OverShoulderSettings s = CameraSettings();
    return s.enabled != 0 && s.first_person != 0;
}

Row CameraSlider(const char *label, const char *help, float min, float max,
                 float step, float ReiPan_OverShoulderSettings::*field,
                 const char *format, std::function<bool()> when = ShoulderOn)
{
    return When(Slider(label, Fixed(help), min, max, step,
                       [field] { return CameraSettings().*field; },
                       [field](float value) {
                           EditCamera([&](ReiPan_OverShoulderSettings &s) {
                               s.*field = value;
                           });
                       },
                       Format(format)),
                std::move(when));
}

Row CameraToggle(const char *label, const char *help,
                 int ReiPan_OverShoulderSettings::*field, const char *off,
                 const char *on, std::function<bool()> when = ShoulderOn)
{
    return When(Toggle(label, Fixed(help),
                       [field] { return CameraSettings().*field != 0; },
                       [field](bool value) {
                           EditCamera([&](ReiPan_OverShoulderSettings &s) {
                               s.*field = value ? 1 : 0;
                           });
                       },
                       off, on),
                std::move(when));
}

Page CameraPage()
{
    Page page{"camera", "Camera", {}};
    std::vector<Row> &rows = page.rows;

    rows.push_back(Choice(
        "Camera view",
        Fixed("The game's own angles, a camera behind her, or her own eyes. "
              "The right stick or mouse looks and R3 centres the view."),
        {"Fixed", "Over the shoulder", "First person"},
        [] { return FirstPersonOn() ? 2 : CameraOn() ? 1 : 0; },
        [](int value) {
            EditCamera([value](ReiPan_OverShoulderSettings &s) {
                s.enabled = value != 0 ? 1 : 0;
                s.first_person = value == 2 ? 1 : 0;
            });
        }));
    rows.push_back(CameraToggle(
        "Shoulder", "Which shoulder the camera looks over.",
        &ReiPan_OverShoulderSettings::side_left, "Right", "Left"));
    rows.push_back(CameraToggle(
        "Collision",
        "Pull in against the rooms and furniture as they are drawn: over a "
        "low table, short of a wall or a closed door.",
        &ReiPan_OverShoulderSettings::collision, "Off", "On"));
    rows.push_back(When(
        Choice("Scare camera",
               Fixed("When the game cuts to an event camera while you can "
                     "still walk -- a ghost appearing, something to look at, "
                     "the dream's graveyard path. Guided: stay over the "
                     "shoulder and turn once towards what the shot frames; "
                     "the right stick or mouse takes over at once. Original: "
                     "the game's own shot. Off: stay over the shoulder. "
                     "Moments that take control away always play their own "
                     "shot."),
               {"Guided", "Original", "Off"},
               [] { return CameraSettings().scare_camera; },
               [](int value) {
                   EditCamera([value](ReiPan_OverShoulderSettings &s) {
                       s.scare_camera = value;
                   });
               }),
        CameraOn));
    rows.push_back(CameraToggle(
        "Follow behind",
        "Drift back behind her while she walks and the right stick is idle.",
        &ReiPan_OverShoulderSettings::auto_follow, "Off", "On"));
    rows.push_back(CameraToggle(
        "Vertical look",
        "Which way up and down turn the camera, on top of the Controls page's "
        "Point of view.",
        &ReiPan_OverShoulderSettings::invert_y, "Normal", "Reverse", CameraOn));

    rows.push_back(CameraToggle(
        "180 degree turn", "Press Run while moving backwards to turn around.",
        &ReiPan_OverShoulderSettings::quick_turn, "Off", "On"));
    rows.push_back(When(
        Choice("L3 run", Fixed("Hold L3 to run or press it to toggle running until you stop."),
               {"Off", "Hold", "Toggle"},
               [] { return CameraSettings().l3_run; },
               [](int value) {
                   EditCamera([value](ReiPan_OverShoulderSettings &s) {
                       s.l3_run = value;
                   });
               }),
        CameraOn));
    rows.push_back(CameraSlider("Character turn speed", "How fast the character turns while moving.",
                                1.0f, 30.0f, 0.1f,
                                &ReiPan_OverShoulderSettings::turn_speed_deg, "%.1f"));

    rows.push_back(Heading("Framing"));
    rows.push_back(CameraSlider("Distance", "How far behind her the camera hangs.",
                                10.0f, 45.0f, 0.5f,
                                &ReiPan_OverShoulderSettings::distance, "%.1f"));
    rows.push_back(CameraSlider("Height", "How high above her feet it looks from.",
                                10.0f, 32.0f, 0.5f,
                                &ReiPan_OverShoulderSettings::height, "%.1f"));
    rows.push_back(CameraSlider("Target height", "Raise or lower the point the camera looks at.",
                                -10.0f, 10.0f, 0.5f,
                                &ReiPan_OverShoulderSettings::target_height, "%.1f"));
    rows.push_back(CameraSlider("Default pitch", "Vertical angle when the camera recenters.",
                                -40.0f, 35.0f, 1.0f,
                                &ReiPan_OverShoulderSettings::rest_pitch_deg, "%.0f"));
    rows.push_back(CameraSlider("Shoulder offset", "How far to the side of her it sits.",
                                0.0f, 12.0f, 0.25f,
                                &ReiPan_OverShoulderSettings::side, "%.2f"));
    rows.push_back(CameraSlider("Field of view", "Vertical, in degrees.",
                                35.0f, 80.0f, 1.0f,
                                &ReiPan_OverShoulderSettings::fov_deg, "%.0f"));
    rows.push_back(CameraSlider("First-person field of view",
                                "Vertical, in degrees. The Camera Obscura's is about 48.",
                                45.0f, 90.0f, 1.0f,
                                &ReiPan_OverShoulderSettings::first_person_fov, "%.0f",
                                FirstPersonOn));
    rows.push_back(CameraSlider("Look speed", "How fast the right stick turns it.",
                                0.25f, 3.0f, 0.05f,
                                &ReiPan_OverShoulderSettings::sensitivity, "%.2fx",
                                CameraOn));
    rows.push_back(CameraSlider("Stick horizontal speed", "Scale horizontal camera speed for the right stick.",
                                0.1f, 3.0f, 0.05f,
                                &ReiPan_OverShoulderSettings::stick_yaw_speed, "%.2fx",
                                CameraOn));
    rows.push_back(CameraSlider("Stick vertical speed", "Scale vertical camera speed for the right stick.",
                                0.1f, 3.0f, 0.05f,
                                &ReiPan_OverShoulderSettings::stick_pitch_speed, "%.2fx",
                                CameraOn));
    rows.push_back(CameraSlider("Smoothing", "How far the camera lags her movement.",
                                0.0f, 0.8f, 0.05f,
                                &ReiPan_OverShoulderSettings::smoothing, "%.2f"));

    rows.push_back(Heading(""));
    rows.push_back(RestorePageDefaults([] {
        ReiPan_OverShoulderSettings defaults;
        ReiPan_OverShoulderDefaults(&defaults);
        ReiPan_OverShoulderSetSettings(&defaults);
        ReiPan_ConfigCaptureAndSave();
    }));
    return page;
}

/* ---------------------------------------------------------------------------
 *  Building the document.
 * ------------------------------------------------------------------------ */

std::string RowId(int page, int row)
{
    return "row-" + std::to_string(page) + "-" + std::to_string(row);
}

std::string RowRml(const Row &row, int page, int index)
{
    using ReiPanRmlCommon::Escape;
    const std::string id = RowId(page, index);
    if (row.kind == RowKind::Heading && !row.names.empty())
    {
        std::string rml = "<div class=\"heading columns\" id=\"" + id +
                          "\"><span class=\"heading-label\">" + Escape(Translate(row.label)) +
                          "</span><span class=\"column-titles\">";
        for (const std::string &name : row.names)
        {
            rml += "<span class=\"column\">" + Escape(Translate(name)) + "</span>";
        }
        return rml + "</span></div>";
    }
    if (row.kind == RowKind::Heading)
    {
        return "<div class=\"heading\" id=\"" + id + "\">" + Escape(Translate(row.label)) +
               "</div>";
    }
    if (row.kind == RowKind::Binding)
    {
        return "<div class=\"row selectable binding\" id=\"" + id +
               "\"><span class=\"row-label\">" + Escape(Translate(row.label)) +
               "</span><span class=\"row-value\"><span class=\"cell keyboard\" id=\"" +
               id + "-cell0\"></span><span class=\"cell controller\" id=\"" + id +
               "-cell1\"></span></span></div>";
    }

    const char *kind = row.kind == RowKind::Choice   ? "choice"
                       : row.kind == RowKind::Slider ? "slider"
                                                     : "action";
    std::string rml = "<div class=\"row selectable " + std::string(kind) +
                      "\" id=\"" + id + "\"><span class=\"row-label\">" +
                      Escape(Translate(row.label)) + "</span><span class=\"row-value\">";
    if (row.kind == RowKind::Action)
    {
        rml += "<span class=\"value action-value\" id=\"" + id + "-value\">" +
               Escape(Translate(row.action)) + "</span>";
    }
    else
    {
        rml += "<span class=\"arrow left\">" + std::string(kArrowLeft) + "</span>";
        if (row.kind == RowKind::Slider)
        {
            /* The value where a choice's goes, the gauge under it. */
            rml += "<span class=\"slide\"><span class=\"value\" id=\"" + id +
                   "-value\"></span><span class=\"track\" id=\"" + id +
                   "-track\"><span class=\"fill\" id=\"" + id +
                   "-fill\"><span class=\"knob\"></span></span></span></span>";
        }
        else
        {
            rml += "<span class=\"value\" id=\"" + id + "-value\"></span>";
        }
        rml += "<span class=\"arrow right\">" + std::string(kArrowRight) + "</span>";
    }
    rml += "</span></div>";
    return rml;
}

void BuildPages()
{
    g_opt.pages.clear();
    g_opt.pages.push_back(GamePage());
    g_opt.pages.push_back(DisplayPage());
    g_opt.pages.push_back(GraphicsPage());
    g_opt.pages.push_back(AudioPage());
    g_opt.pages.push_back(ControlsPage());
    g_opt.pages.push_back(BindingsPage());
    g_opt.pages.push_back(CameraPage());
    g_opt.pages.push_back(CrtPage());

    using ReiPanRmlCommon::Escape;
    std::string tabs;
    std::string pages;
    for (int p = 0; p < (int)g_opt.pages.size(); p++)
    {
        const Page &page = g_opt.pages[p];
        tabs += "<span class=\"tab\" id=\"tab-" + std::to_string(p) + "\">" +
                Escape(Translate(page.name)) + "</span>";
        pages += "<div class=\"page hidden\" id=\"page-" + std::string(page.id) +
                 "\">";
        for (int r = 0; r < (int)page.rows.size(); r++)
        {
            pages += RowRml(page.rows[r], p, r);
        }
        pages += "</div>";
    }
    g_opt.tabs->SetInnerRML(tabs);
    g_opt.pages_root->SetInnerRML(pages);

    g_opt.row_of.clear();
    for (int p = 0; p < (int)g_opt.pages.size(); p++)
    {
        Page &page = g_opt.pages[p];
        page.element = g_opt.document->GetElementById(std::string("page-") + page.id);
        page.tab = g_opt.document->GetElementById("tab-" + std::to_string(p));
        page.selected = -1;
        for (int r = 0; r < (int)page.rows.size(); r++)
        {
            Row &row = page.rows[r];
            const std::string id = RowId(p, r);
            row.element = g_opt.document->GetElementById(id);
            row.value = g_opt.document->GetElementById(id + "-value");
            row.track = g_opt.document->GetElementById(id + "-track");
            row.fill = g_opt.document->GetElementById(id + "-fill");
            row.shown_value.clear();
            row.shown_fill = -1.0f;
            row.shown_enabled = -1;
            if (row.kind == RowKind::Binding)
            {
                row.cells[kCellKeyboard] = g_opt.document->GetElementById(id + "-cell0");
                row.cells[kCellController] = g_opt.document->GetElementById(id + "-cell1");
            }
            if (row.element != nullptr)
            {
                g_opt.row_of[row.element] = {p, r};
            }
        }
    }
}

/* ---------------------------------------------------------------------------
 *  Values.
 * ------------------------------------------------------------------------ */

float SliderFraction(const Row &row, float value)
{
    if (row.logarithmic)
    {
        return (std::log(value) - std::log(row.min)) /
               (std::log(row.max) - std::log(row.min));
    }
    return (value - row.min) / (row.max - row.min);
}

float SliderFromFraction(const Row &row, float fraction)
{
    fraction = std::clamp(fraction, 0.0f, 1.0f);
    if (row.logarithmic)
    {
        return std::exp(std::log(row.min) +
                        fraction * (std::log(row.max) - std::log(row.min)));
    }
    const float value = row.min + fraction * (row.max - row.min);
    return row.min + std::round((value - row.min) / row.step) * row.step;
}

void Changed(const Row &row)
{
    if (row.input_setting)
    {
        ReiPanUi::NoteSettingsChanged();
    }
}

void SetSlider(Row &row, float value)
{
    value = std::clamp(value, row.min, row.max);
    if (value != row.get_value())
    {
        row.set_value(value);
        Changed(row);
    }
}

/* Left (-1) or right (+1).  Choices go round; sliders stop at their ends,
 * and the tick only sounds when something moved. */
void Adjust(Row &row, int direction)
{
    if (!row.IsEnabled())
    {
        return;
    }
    if (row.kind == RowKind::Binding)
    {
        /* Left and right go between the keyboard and the controller. */
        const int cell = std::clamp(row.cell + direction, 0, kCellCount - 1);
        if (cell != row.cell)
        {
            row.cell = cell;
            ReiPanRmlCommon::PlayCursor();
        }
        return;
    }
    if (row.kind == RowKind::Choice)
    {
        const int count = row.Count();
        if (count <= 1)
        {
            return;
        }
        const int current = std::clamp(row.get(), 0, count - 1);
        row.set((current + direction + count) % count);
        Changed(row);
        ReiPanRmlCommon::PlayCursor();
    }
    else if (row.kind == RowKind::Slider)
    {
        const float before = row.get_value();
        float value;
        if (row.logarithmic)
        {
            value = before * std::pow(row.step, (float)direction);
        }
        else
        {
            /* On the step grid, so repeated steps do not drift. */
            const float steps = std::round((before - row.min) / row.step);
            value = row.min + (steps + (float)direction) * row.step;
        }
        SetSlider(row, value);
        if (row.get_value() != before)
        {
            ReiPanRmlCommon::PlayCursor();
        }
    }
}

void Activate(Row &row)
{
    if (!row.IsEnabled())
    {
        return;
    }
    if (row.kind == RowKind::Choice)
    {
        Adjust(row, 1);
    }
    else if (row.kind == RowKind::Binding)
    {
        BeginCapture(row, row.cell);
    }
    else if (row.kind == RowKind::Action)
    {
        ReiPanRmlCommon::PlayDecide();
        row.run();
        Changed(row);
    }
}

std::string ValueText(const Row &row)
{
    switch (row.kind)
    {
    case RowKind::Choice:
        return row.NameOf(std::clamp(row.get(), 0, std::max(row.Count() - 1, 0)));
    case RowKind::Slider:
        return row.format(row.get_value());
    case RowKind::Action:
        return row.action;
    default:
        return "";
    }
}

void RefreshRow(Row &row)
{
    if (row.element == nullptr || row.kind == RowKind::Heading)
    {
        return;
    }
    if (row.kind == RowKind::Binding)
    {
        RefreshBindingRow(row);
        return;
    }
    const int enabled = row.IsEnabled() ? 1 : 0;
    if (enabled != row.shown_enabled)
    {
        row.element->SetClass("disabled", enabled == 0);
        row.shown_enabled = enabled;
    }
    const std::string text = ValueText(row);
    if (row.value != nullptr && text != row.shown_value)
    {
        row.value->SetInnerRML(ReiPanRmlCommon::Escape(Translate(text)));
        row.shown_value = text;
    }
    if (row.fill != nullptr)
    {
        const float fraction =
            std::clamp(SliderFraction(row, row.get_value()), 0.0f, 1.0f);
        if (std::fabs(fraction - row.shown_fill) > 0.001f)
        {
            row.fill->SetProperty("width", Printf("%.2f%%", fraction * 100.0));
            row.shown_fill = fraction;
        }
    }
}

/* ---------------------------------------------------------------------------
 *  The cursor and the sections.
 * ------------------------------------------------------------------------ */

Page &CurrentPage()
{
    return g_opt.pages[g_opt.page];
}

Row *SelectedRow()
{
    Page &page = CurrentPage();
    if (page.selected < 0 || page.selected >= (int)page.rows.size())
    {
        return nullptr;
    }
    return &page.rows[page.selected];
}

void Select(int index, bool scroll)
{
    Page &page = CurrentPage();
    if (page.selected >= 0 && page.selected < (int)page.rows.size() &&
        page.rows[page.selected].element != nullptr)
    {
        page.rows[page.selected].element->SetClass("selected", false);
    }
    page.selected = index;
    if (index >= 0 && index < (int)page.rows.size() &&
        page.rows[index].element != nullptr)
    {
        Rml::Element *element = page.rows[index].element;
        element->SetClass("selected", true);
        if (scroll)
        {
            /* The heading above a section's first row comes into view with
             * it, so the cursor never sits under an unlabelled group. */
            Rml::Element *target = element;
            if (index > 0 && page.rows[index - 1].kind == RowKind::Heading &&
                page.rows[index - 1].element != nullptr)
            {
                target = page.rows[index - 1].element;
            }
            target->ScrollIntoView(Rml::ScrollAlignment::Nearest);
            element->ScrollIntoView(Rml::ScrollAlignment::Nearest);
        }
    }
}

int NextSelectable(const Page &page, int from, int direction)
{
    for (int i = from + direction; i >= 0 && i < (int)page.rows.size();
         i += direction)
    {
        if (page.rows[i].Selectable())
        {
            return i;
        }
    }
    return -1;
}

void MoveCursor(int direction)
{
    Page &page = CurrentPage();
    const int next = NextSelectable(page, page.selected, direction);
    if (next >= 0)
    {
        Select(next, true);
        ReiPanRmlCommon::PlayCursor();
    }
}

void ShowPage(int index, bool sound)
{
    const int count = (int)g_opt.pages.size();
    index = (index % count + count) % count;
    for (int p = 0; p < count; p++)
    {
        Page &page = g_opt.pages[p];
        if (page.element != nullptr)
        {
            page.element->SetClass("hidden", p != index);
        }
        if (page.tab != nullptr)
        {
            page.tab->SetClass("active", p == index);
        }
    }
    g_opt.page = index;
    Page &page = CurrentPage();
    if (page.id == std::string_view("bindings"))
        RefreshBindingState();
    for (Row &row : page.rows)
    {
        RefreshRow(row);
    }
    int selected = page.selected;
    if (selected < 0 || !page.rows[selected].Selectable())
    {
        selected = NextSelectable(page, -1, 1);
    }
    Select(selected, true);
    if (sound)
    {
        ReiPanRmlCommon::PlayCursor();
    }
}

void CloseByPlayer()
{
    ReiPanRmlCommon::PlayCancel();
    ReiPan_RmlOptionsClose();
}

/* ---------------------------------------------------------------------------
 *  Input.
 * ------------------------------------------------------------------------ */

void HandleKey(Rml::Event &event)
{
    const int key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
    const bool shift = event.GetParameter<int>("shift_key", 0) != 0;
    if (g_opt.capture.active)
    {
        if (key == Rml::Input::KI_ESCAPE)
            CancelCapture();
        event.StopPropagation();
        return;
    }
    if (g_opt.confirm.HandleKey(key))
    {
        event.StopPropagation();
        return;
    }

    Row *row = SelectedRow();
    switch (key)
    {
    /* Delete, Backspace or Square: a binding cell left unbound. */
    case Rml::Input::KI_DELETE:
    case Rml::Input::KI_BACK:
        if (row != nullptr && row->kind == RowKind::Binding)
        {
            ClearCell(*row, row->cell);
        }
        break;
    case Rml::Input::KI_UP: MoveCursor(-1); break;
    case Rml::Input::KI_DOWN: MoveCursor(1); break;
    case Rml::Input::KI_LEFT:
        if (row != nullptr)
        {
            Adjust(*row, -1);
        }
        break;
    case Rml::Input::KI_RIGHT:
        if (row != nullptr)
        {
            Adjust(*row, 1);
        }
        break;
    case Rml::Input::KI_RETURN:
    case Rml::Input::KI_NUMPADENTER:
    case Rml::Input::KI_SPACE:
        if (row != nullptr)
        {
            Activate(*row);
        }
        break;
    case Rml::Input::KI_HOME:
        Select(NextSelectable(CurrentPage(), -1, 1), true);
        break;
    case Rml::Input::KI_END:
        Select(NextSelectable(CurrentPage(), (int)CurrentPage().rows.size(), -1),
               true);
        break;
    case Rml::Input::KI_PRIOR:
    case Rml::Input::KI_Q: ShowPage(g_opt.page - 1, true); break;
    case Rml::Input::KI_NEXT:
    case Rml::Input::KI_E: ShowPage(g_opt.page + 1, true); break;
    /* Tab, and SELECT with it. */
    case Rml::Input::KI_TAB: ShowPage(g_opt.page + (shift ? -1 : 1), true); break;
    case Rml::Input::KI_ESCAPE: CloseByPlayer(); break;
    default: return;
    }
    event.StopPropagation();
}

/* The row an event happened in, walking up from its target. */
Row *RowAt(Rml::Element *element, RowRef *ref_out)
{
    for (; element != nullptr; element = element->GetParentNode())
    {
        auto found = g_opt.row_of.find(element);
        if (found != g_opt.row_of.end())
        {
            if (ref_out != nullptr)
            {
                *ref_out = found->second;
            }
            return &g_opt.pages[found->second.page].rows[found->second.row];
        }
    }
    return nullptr;
}

bool HasAncestorClass(Rml::Element *element, const char *name, Rml::Element **found)
{
    for (; element != nullptr; element = element->GetParentNode())
    {
        if (element->IsClassSet(name))
        {
            if (found != nullptr)
            {
                *found = element;
            }
            return true;
        }
    }
    return false;
}

void DragTo(Row &row, float mouse_x)
{
    if (row.track == nullptr)
    {
        return;
    }
    const float left = row.track->GetAbsoluteOffset(Rml::BoxArea::Border).x;
    const float width = row.track->GetBox().GetSize(Rml::BoxArea::Border).x;
    if (width <= 0.0f)
    {
        return;
    }
    SetSlider(row, SliderFromFraction(row, (mouse_x - left) / width));
}

void HandlePointer(Rml::Event &event)
{
    Rml::Element *target = event.GetTargetElement();
    if (g_opt.capture.active)
    {
        if (event == Rml::EventId::Click && event.GetParameter<int>("button", 0) == 0)
        {
            for (; target != nullptr; target = target->GetParentNode())
            {
                if (target->GetId() == "capture-cancel")
                {
                    CancelCapture();
                    break;
                }
                if (target->GetId() == "capture-clear")
                {
                    if (Row *row = CaptureRow())
                        ClearCell(*row, g_opt.capture.cell);
                    CancelCapture();
                    break;
                }
            }
        }
        return;
    }
    const float mouse_x = event.GetParameter<float>("mouse_x", 0.0f);

    if (event == Rml::EventId::Mouseup)
    {
        g_opt.dragging = {-1, -1};
        return;
    }
    if (event == Rml::EventId::Mousemove)
    {
        if (g_opt.dragging.page == g_opt.page && g_opt.dragging.row >= 0)
        {
            DragTo(CurrentPage().rows[g_opt.dragging.row], mouse_x);
        }
        return;
    }
    if (g_opt.confirm.IsOpen())
    {
        return;
    }

    Rml::Element *tagged = nullptr;
    RowRef ref{-1, -1};
    Row *row = RowAt(target, &ref);
    if (event == Rml::EventId::Mouseover)
    {
        if (ReiPanRml::PointerActive() && row != nullptr &&
            ref.page == g_opt.page && row->Selectable())
        {
            if (ref.row != CurrentPage().selected)
            {
                Select(ref.row, false);
            }
            if (row->kind == RowKind::Binding && HasAncestorClass(target, "cell", &tagged))
            {
                row->cell = tagged->IsClassSet("controller") ? kCellController
                                                             : kCellKeyboard;
            }
        }
        return;
    }
    if (event == Rml::EventId::Mousedown)
    {
        if (event.GetParameter<int>("button", -1) == 0 &&
            ref.page == g_opt.page && row != nullptr &&
            row->kind == RowKind::Slider && row->IsEnabled() &&
            HasAncestorClass(target, "slide", nullptr))
        {
            g_opt.dragging = ref;
            DragTo(*row, mouse_x);
        }
        return;
    }

    /* Click. */
    if (event != Rml::EventId::Click || event.GetParameter<int>("button", 0) != 0)
        return;
    if (HasAncestorClass(target, "tab", &tagged))
    {
        const int index = std::atoi(tagged->GetId().c_str() + 4);
        if (index != g_opt.page)
        {
            ShowPage(index, true);
        }
        return;
    }
    if (HasAncestorClass(target, "prompt", &tagged))
    {
        const Rml::String &id = tagged->GetId();
        if (id == "prompt-back")
        {
            CloseByPlayer();
        }
        else if (id == "prompt-next")
        {
            ShowPage(g_opt.page + 1, true);
        }
        else if (id == "prompt-clear")
        {
            if (Row *selected = SelectedRow();
                selected != nullptr && selected->kind == RowKind::Binding)
            {
                ClearCell(*selected, selected->cell);
            }
        }
        else if (id == "prompt-move" || id == "prompt-adjust")
        {
            Rml::Element *badge = nullptr;
            if (HasAncestorClass(target, "key", &badge))
            {
                const int direction = badge == tagged->GetChild(0) ? -1 : 1;
                if (id == "prompt-move")
                    MoveCursor(direction);
                else if (Row *selected = SelectedRow())
                    Adjust(*selected, direction);
            }
        }
        return;
    }
    if (row == nullptr || ref.page != g_opt.page)
    {
        return;
    }
    if (row->Selectable())
        Select(ref.row, false);
    if (row->kind == RowKind::Binding)
    {
        if (HasAncestorClass(target, "cell", &tagged))
            BeginCapture(*row, tagged->IsClassSet("controller") ? kCellController : kCellKeyboard);
        return;
    }
    if (HasAncestorClass(target, "arrow", &tagged))
    {
        Adjust(*row, tagged->IsClassSet("left") ? -1 : 1);
    }
    else if (row->kind != RowKind::Slider)
    {
        Activate(*row);
    }
}

void Listener::ProcessEvent(Rml::Event &event)
{
    if (!g_opt.open)
    {
        return;
    }
    if (event == Rml::EventId::Keydown)
    {
        HandleKey(event);
    }
    else
    {
        HandlePointer(event);
    }
}

void RefreshHelpAndPrompts()
{
    std::string help;
    if (const Row *row = SelectedRow(); row != nullptr && !g_opt.confirm.IsOpen())
    {
        if (row->kind == RowKind::Binding)
            help = BindingHelp(*row);
        else if (row->help)
            help = Translate(row->help());
        if (!row->IsEnabled() && !help.empty())
        {
            help += UiText(" (Not available with the current settings.)");
        }
    }
    if (help != g_opt.shown_help && g_opt.help != nullptr)
    {
        g_opt.help->SetInnerRML(ReiPanRmlCommon::Escape(help));
        g_opt.shown_help = help;
    }

    static const ReiPanRmlCommon::Prompt kPrompts[] = {
        {"\xe2\x86\x91 / \xe2\x86\x93", SDL_GAMEPAD_BUTTON_DPAD_UP, "Move cursor", "prompt-move",
         SDL_GAMEPAD_BUTTON_DPAD_DOWN},
        {"\xe2\x86\x90 / \xe2\x86\x92", SDL_GAMEPAD_BUTTON_DPAD_LEFT, "Adjust", "prompt-adjust",
         SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
        {"Q / E", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, "Section", "prompt-next",
         SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
        {"Enter", SDL_GAMEPAD_BUTTON_SOUTH, "Select", nullptr},
        {"Esc", SDL_GAMEPAD_BUTTON_NORTH, "Back", "prompt-back"},
    };
    static const ReiPanRmlCommon::Prompt kBindingPrompts[] = {
        kPrompts[0], kPrompts[1], kPrompts[2],
        {"Enter", SDL_GAMEPAD_BUTTON_SOUTH, "Change", nullptr},
        {"Del", SDL_GAMEPAD_BUTTON_WEST, "Clear", "prompt-clear"},
        kPrompts[4],
    };
    const Row *selected = SelectedRow();
    std::string prompts = selected != nullptr && selected->kind == RowKind::Binding
        ? ReiPanRmlCommon::PromptsRml(kBindingPrompts, SDL_arraysize(kBindingPrompts))
        : ReiPanRmlCommon::PromptsRml(kPrompts, SDL_arraysize(kPrompts));
    if (prompts != g_opt.shown_prompts && g_opt.prompts != nullptr)
    {
        g_opt.prompts->SetInnerRML(prompts);
        g_opt.shown_prompts = prompts;
    }
}
}

namespace ReiPanRmlOptions
{
bool Init(Rml::Context *context)
{
    g_opt.context = context;
    if (context == nullptr)
    {
        return false;
    }
    g_opt.document = ReiPanRml::LoadDocument(context, kDocumentPath);
    if (g_opt.document == nullptr)
    {
        SDL_Log("ReiPan RmlUi: could not load %s", kDocumentPath);
        return false;
    }
    g_opt.tabs = g_opt.document->GetElementById("tabs");
    g_opt.pages_root = g_opt.document->GetElementById("pages");
    g_opt.help = g_opt.document->GetElementById("help");
    g_opt.prompts = g_opt.document->GetElementById("prompts");
    g_opt.capture_dialog = g_opt.document->GetElementById("key-capture");
    g_opt.capture_label = g_opt.document->GetElementById("capture-label");
    g_opt.capture_note = g_opt.document->GetElementById("capture-note");
    Rml::Element *capture_clear = g_opt.document->GetElementById("capture-clear");
    Rml::Element *capture_cancel = g_opt.document->GetElementById("capture-cancel");
    if (g_opt.tabs == nullptr || g_opt.pages_root == nullptr ||
        g_opt.capture_dialog == nullptr || g_opt.capture_label == nullptr ||
        g_opt.capture_note == nullptr || capture_clear == nullptr || capture_cancel == nullptr)
    {
        SDL_Log("ReiPan RmlUi: %s is missing #tabs or #pages", kDocumentPath);
        g_opt.document->Close();
        g_opt.document = nullptr;
        return false;
    }
    g_opt.confirm.Attach(g_opt.document, "confirm");
    capture_clear->SetInnerRML(ReiPanRmlCommon::Escape(UiText("Clear binding")));
    capture_cancel->SetInnerRML(ReiPanRmlCommon::Escape(UiText("Cancel")));
    for (Rml::EventId id : {Rml::EventId::Keydown, Rml::EventId::Click,
                            Rml::EventId::Mouseover, Rml::EventId::Mousedown,
                            Rml::EventId::Mousemove, Rml::EventId::Mouseup})
    {
        g_opt.document->AddEventListener(id, &g_listener);
    }
    return true;
}

void Shutdown()
{
    g_opt.confirm.Detach();
    /* The context owns the document and takes it down with it. */
    g_opt = OptionsState();
}

void Frame()
{
    if (!g_opt.open)
    {
        return;
    }

    if (g_opt.capture.active && SDL_GetTicks() >= g_opt.capture_deadline)
        CancelCapture();
    UpdateDisplayPreview();
    /* Every frame, because a setting can move under the screen -- Alt+Enter,
     * the overlay -- and one that enables another greys or frees it. */
    Page &page = CurrentPage();
    if (page.id == std::string_view("bindings"))
        RefreshBindingState();
    for (Row &row : page.rows)
    {
        RefreshRow(row);
    }
    if (const Row *row = SelectedRow(); row == nullptr || !row->Selectable())
    {
        const int next = NextSelectable(page, page.selected, 1);
        Select(next >= 0 ? next : NextSelectable(page, page.selected, -1), true);
    }
    RefreshHelpAndPrompts();
}

bool CaptureBindingEvent(const SDL_Event &event)
{
    if (!g_opt.open)
        return false;
    if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST)
    {
        CancelCapture();
        g_opt.held = Held();
        return false;
    }
    return g_opt.capture.active ? TakeCaptureEvent(event) : TakeHeldEvent(event);
}
}

extern "C" {

int ReiPan_RmlOptionsOpen(int from)
{
    if (g_opt.document == nullptr)
    {
        return 0;
    }
    g_opt.from = from;
    g_opt.dragging = {-1, -1};
    g_opt.shown_help.clear();
    g_opt.shown_prompts.clear();
    g_opt.confirm.Close();
    g_opt.pending_display = CurrentDisplay();
    /* Rebuilt on every open: what the pages hold depends on where the screen
     * was opened from, and on the hardware. */
    BuildPages();
    g_opt.open = true;
    g_opt.document->Show(Rml::ModalFlag::Modal, Rml::FocusFlag::Document);
    ShowPage(0, false);
    RefreshHelpAndPrompts();
    ReiPanRmlCommon::PlayDecide();
    SDL_Log("ReiPan RmlUi: options opened from %s",
            from == REIPAN_RML_OPTIONS_FROM_TITLE ? "title" : "pause");
    return 1;
}

void ReiPan_RmlOptionsClose(void)
{
    CancelCapture();
    g_opt.held = Held();
    CancelDisplayPreview();
    if (g_opt.open)
        ReiPan_ConfigCaptureAndSave();
    if (g_opt.document != nullptr)
    {
        g_opt.confirm.Close();
        g_opt.document->Hide();
    }
    g_opt.open = false;
    g_opt.dragging = {-1, -1};
}

int ReiPan_RmlOptionsIsOpen(void)
{
    return g_opt.open ? 1 : 0;
}

int ReiPan_RmlOptionsDisplayPreviewActive(void)
{
    return g_opt.preview_deadline != 0;
}
}
