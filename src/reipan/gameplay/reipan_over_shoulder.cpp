/* ==========================================================================
 *  reipan_over_shoulder.cpp  (the over-the-shoulder camera)
 *
 *  See reipan_over_shoulder.h.  Ported from MikuPan's (MikuPanOTS,
 *  src/mikupan/gameplay/mikupan_over_shoulder.cpp) to FF3: world units about
 *  1/28 of FF1's (Rei stands about 27 tall), a 30 Hz tick instead of 60,
 *  the GRA3D camera instead of FF1's, and the game's own camera-relative
 *  walking given this camera's heading instead of a movement replacement.
 * ======================================================================== */

#include "reipan/gameplay/reipan_over_shoulder.h"

#include "graphics/graph3d/gra3d.h"             // gra3dGetCamera, gra3dcamSet*, gra3dApplyCamera
#include "ingame/ingame_wrk.h"                  // ingame_wrk.plyr_wrk
#include "ingame/plyr/player.h"                 // PLYR_WRK, PLYR_MODE_*, PLYR_FLG_*
#include "ingame/plyr/plyr_sub.h"               // PlyrGetJointPos: the eye
#include "ingame/plyr/unit_ctl.h"               // GetStickRaw
#include "ingame/story_door.h"                 // MapDoorModeIsOpen
#include "ingame/story_menu.h"                   // IsLockTblOn
#include "outgame/option.h"                     // GetOptionWrk: b09, the look stick's y
#include "reipan/gameplay/reipan_ots_geometry.h"
#include "reipan/io/reipan_game_mouse.h"        // the mouse turns it too
#include "system/os/system.h"                    // GetSysWrk: the game tick
#include "reipan/io/reipan_log.h"                // ReiPan_LogPrintf
#include "system/pad/pad.h"                     // pad_wrk
#include "system/pad/pad_ctrl.h"                // IsPadLocked

#include <math.h>
#include <string.h>

namespace
{

constexpr float kPi = 3.14159265f;

float Deg(float d)
{
    return d * kPi / 180.0f;
}

float TickResponse(float fraction)
{
    return kGameTicksPerDiscFrame == 1 ? fraction : 1.0f - sqrtf(1.0f - fraction);
}

/* A per-frame fraction kept from one game tick to the next, at the same
 * speed as the 30 Hz reference build. */
float EaseKeep(float fraction)
{
    return 1.0f - TickResponse(1.0f - fraction);
}

/* ---- tuning (FF3 world units, per 30 Hz frame) --------------------------- */

/* Pitch limits: further down lifts the camera into low ceilings, further up
 * drops it to the floor. */
constexpr float kPitchMinDeg = -40.0f;
constexpr float kPitchMaxDeg = 35.0f;
constexpr float kDefaultPitchDeg = -8.0f;
constexpr float kDefaultTurnDeg = 9.7f;
constexpr int   kQuickTurnTicks = 9 * kGameTicksPerDiscFrame; // 0.3 seconds

/* Right-stick speed at full tilt, degrees a tick. */
constexpr float kStickYawDeg = 6.4f / kGameTicksPerDiscFrame;
constexpr float kStickPitchDeg = 4.4f / kGameTicksPerDiscFrame;
constexpr int   kStickDeadzone = 24;

/* The camera as a sphere against the drawn scenery: its radius, how far in
 * front of a hit it stops, and the size below which a piece is a rope, a
 * pole or a candle and is looked past. */
constexpr float kCameraRadius = 1.0f;
constexpr float kGeomMargin = 1.1f;
constexpr float kShoulderMargin = 1.3f;
constexpr float kThinPiece = 2.2f;

/* Walls clamp at once so the camera never sees through them; after any pull
 * in it holds its distance a moment before easing back out, so narrow
 * corridors do not pump. */
constexpr float kBoomEaseOut = 0.12f;
constexpr int   kBoomHoldTicks = 10 * kGameTicksPerDiscFrame;
constexpr float kShoulderPullRate = 0.51f;
constexpr float kShoulderEaseOut = 0.10f;

/* Keep the camera between these heights above the feet (Y grows down). */
constexpr float kMinHeight = 2.2f;
constexpr float kMaxHeight = 48.0f;

/* Below this boom the camera sits inside the shoulder; the gap between the
 * two stops the model flickering at the threshold. */
constexpr float kHideModelBoom = 5.0f;
constexpr float kShowModelBoom = 7.0f;

/* Nor may it stand inside her body, which a short boom pitched steeply up or
 * down reaches however long the boom is: within this distance of the line
 * from her feet to the top of her head (kBodyHeight), with the same gap. */
constexpr float kHideBodyRadius = 5.0f;
constexpr float kShowBodyRadius = 6.5f;
constexpr float kBodyHeight = 29.0f;

/* Blend from the previous camera when it was near enough to be the same
 * shot (lowering the viewfinder, an event camera that ends where we are). */
constexpr int   kBlendTicks = 6 * kGameTicksPerDiscFrame;
constexpr float kBlendMaxDist = 64.0f;

/* Ticks of right-stick silence before the camera drifts back behind the
 * player, and the drift's and R3's rates. */
constexpr int   kAutoFollowDelay = 23 * kGameTicksPerDiscFrame;
constexpr float kAutoFollowRate = 0.06f;
constexpr float kRecenterRate = 0.39f;

/* After another camera has had the screen, keep the player's camera angle if
 * she is still standing where she was and facing the same way. */
constexpr float kResumeMaxMove = 11.0f;
constexpr float kResumeMaxTurnDeg = 25.0f;

/* Ticks the player must have been free to walk before this camera takes
 * over an event camera, so a lock that lifts for a tick between two of a
 * scene's shots does not flash it in. */
constexpr int   kEventFreeTicks = 6 * kGameTicksPerDiscFrame;

/* Guided: turn towards what an event camera's shot frames, unless it is
 * already comfortably on screen or the shot only watches the player.  The
 * right stick, the mouse or R3 take over at once.  MikuPan's tuning, at 30 Hz
 * and in FF3's units. */
constexpr int   kGuideTicks = 25 * kGameTicksPerDiscFrame;
constexpr float kGuideRate = 0.26f;
constexpr float kGuideDoneDeg = 1.5f;
constexpr float kGuideMinDist = 11.0f;
constexpr float kGuideVisibleYaw = 0.40f;    /* fraction of the field of view */
constexpr float kGuideVisiblePitch = 0.30f;

/* An event camera moving further than this in a tick has cut to a new shot. */
constexpr float kEventCutDist = 20.0f;

/* The pivot snaps rather than eases when the player moves this far in one
 * tick (a door into the next room, a warp). */
constexpr float kPivotSnap = 14.0f;

/* Looking from the camera this far ahead keeps the target stable however
 * short the boom gets. */
constexpr float kLookDistance = 40.0f;

/* The first-person view.  Its pitch limit is the viewfinder's, so the hand-over
 * never has to clamp; the stick is slower than the orbit's and squared, so a
 * small push gives a fine turn. */
constexpr float kEyePitchDeg = 60.0f;
constexpr float kEyeStickYawDeg = 5.0f;
constexpr float kEyeStickPitchDeg = 3.0f;

/* The eye follows her head's height at this rate, which keeps a trace of the
 * step without the bob, and falls back to the default when the model has no
 * pose to read. */
constexpr float kEyeHeightEase = 0.2f;
constexpr float kEyeHeightDefault = -24.0f;
constexpr float kEyeHeightMin = -40.0f;
constexpr float kEyeHeightMax = -5.0f;

/* A door puts her on its mark in one tick, and a locked one puts her back; the
 * view is carried over instead, with this much of the way left each tick. */
constexpr float kDoorEase = 0.8f;
constexpr float kDoorCarryMax = 40.0f;

/* Lowering the Camera Obscura blends the last of the way to the eye; any shot
 * further off than this is a cut. */
constexpr float kEyeBlendMaxDist = 6.0f;

// Logical masks after player bindings (sdk/libpad.cpp).
constexpr unsigned short kPadL3 = 0x0200;
constexpr unsigned short kPadR3 = 0x0400;
constexpr unsigned short kPadL1 = 0x0004;
constexpr unsigned short kPadStart = 0x0800;

/* ---- state --------------------------------------------------------------- */

ReiPan_OverShoulderSettings g_set;
bool                        g_set_init = false;

int   g_active = 0;          // on screen this frame
int   g_was_active = 0;      // and last frame
int   g_game_camera = 0;     // REIPAN_OTS_CAM_*: what CameraMain ran
int   g_logged_camera = -1;
u_int g_ctrl_tick = 0;
float g_yaw = 0.0f;
float g_pitch = 0.0f;
float g_boom = 0.0f;
int   g_boom_hold = 0;
float g_shoulder_scale = 1.0f;
float g_pivot[3];
int   g_pivot_valid = 0;
const PLYR_WRK *g_pivot_owner = nullptr;
const PLYR_WRK *g_finder_sync_owner = nullptr;
int   g_hide_model = 0;
int   g_blend_hide = 0;

int   g_look_idle = 0;
int   g_walk_free_ticks = 0;     // ticks the player has been free to walk

/* Event shots, for the Scare camera's Guided. */
int   g_event_prev = 0;          // the game ran an event camera last tick
float g_event_last_pos[3];
int   g_guide_pending = 0;       // a new shot not looked towards yet
int   g_guide_ticks = 0;
float g_guide_yaw = 0.0f;
float g_guide_target[3];         // world point captured once per event shot
int   g_recenter = 0;

/* The game's own camera, kept while this one is on screen, so its cameras
 * that ease from where they were keep easing from their shot. */
GRA3DCAMERA        g_stock_cam;
int                g_stock_valid = 0;
int                g_overrode = 0;
u_int              g_overrode_tick = 0;

/* What was on screen before the stock camera ran this frame, for blends. */
float g_last_p[4];
float g_last_i[4];
int   g_last_valid = 0;

int   g_blend = 0;
float g_blend_p[3];
float g_blend_i[3];

/* Match the game's 12-disc-frame camera change window. Only a direction
 * held into a stock shot needs protecting from a sudden reversal. */
constexpr unsigned kCutHoldTicks = 12 * kGameTicksPerDiscFrame;
float g_move_ref = 0.0f;
int   g_move_latched = 0;
int   g_move_src_prev = -1;
u_int g_move_tick = 0;
u_int g_cut_tick = 0;
float g_cut_input = 10.0f;

struct ShoulderMovement
{
    bool sampled = false;
    // Automatic yaw must not steer a held lateral input around in circles.
    bool following = false;
    float move_input = 10.0f;
    bool run_toggle = false;
    bool was_backward = false;
    bool hold_direction = false;
    float turn_input = 0.0f;
    float turn_start = 0.0f;
    int turn_ticks = 0;
};
ShoulderMovement g_movement;

/* A stair or damage state can pause ordinary movement for a few frames. Keep
 * the user's toggled run choice through that pause while clearing per-frame
 * sampling and turn state. Explicit stop, camera disable, settings changes,
 * and script locks still clear run_toggle at their existing call sites. */
void ResetMovementSample(void)
{
    const bool run_toggle = g_movement.run_toggle;
    g_movement = {};
    g_movement.run_toggle = run_toggle;
}

/* Where the player was when this camera last had the screen. */
int   g_resume_valid = 0;
float g_resume_pos[3];
float g_resume_facing = 0.0f;

/* The first-person view: her eye's height over her feet (Y grows down), where
 * the viewfinder last looked, and what is left of a door's move. */
float g_eye_h = kEyeHeightDefault;
u_int g_finder_tick = 0;
float g_finder_pitch = 0.0f;
int   g_door_prev = 0;
float g_carry_pos[3];
float g_carry_yaw = 0.0f;
float g_eye_last_pos[3];
float g_eye_last_yaw = 0.0f;

/* Where the camera stood when CameraMain() was done, any quake included. */
float g_end_pos[3];

ReiPan_OverShoulderDebug g_debug;

float Clamp(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

float Wrap(float a)
{
    while (a > kPi)
    {
        a -= 2.0f * kPi;
    }
    while (a < -kPi)
    {
        a += 2.0f * kPi;
    }
    return a;
}

float Dist(const float *a, const float *b)
{
    const float dx = a[0] - b[0];
    const float dy = a[1] - b[1];
    const float dz = a[2] - b[2];
    return sqrtf(dx * dx + dy * dy + dz * dz);
}

float StickAxis(u_char value)
{
    const int v = (int)value - 128;
    const int av = v < 0 ? -v : v;
    if (av <= kStickDeadzone)
    {
        return 0.0f;
    }
    const float f = (float)(av - kStickDeadzone) / (float)(127 - kStickDeadzone);
    return Clamp(f, 0.0f, 1.0f) * (v < 0 ? -1.0f : 1.0f);
}

void EnsureSettings()
{
    if (!g_set_init)
    {
        ReiPan_OverShoulderDefaults(&g_set);
        g_set_init = true;
    }
}

PLYR_WRK *Player()
{
    return ingame_wrk.plyr_wrk;
}

bool FirstPerson()
{
    return g_set.enabled && g_set.first_person;
}

float PitchMin()
{
    return Deg(FirstPerson() ? -kEyePitchDeg : kPitchMinDeg);
}

float PitchMax()
{
    return Deg(FirstPerson() ? kEyePitchDeg : kPitchMaxDeg);
}

float ViewFov()
{
    return Deg(FirstPerson() ? g_set.first_person_fov : g_set.fov_deg);
}

void ClampPitch()
{
    g_pitch = Clamp(g_pitch, PitchMin(), PitchMax());
}

/* ---- ownership ----------------------------------------------------------- */

/* The player is in ordinary control: walking, standing, examining.  Not the
 * viewfinder, crawling, a ladder, a door, a hold, the death scene. */
int PlayerInOrdinaryControl(const PLYR_WRK *plyr)
{
    if (plyr == nullptr)
    {
        return 0;
    }
    if (plyr->mode != PLYR_MODE_NORMAL && plyr->mode != PLYR_MODE_11)
    {
        return 0;
    }
    if ((plyr->flags & (PLYR_FLG_HOLD | PLYR_FLG_PZL)) != 0)
    {
        return 0;
    }
    if ((plyr->_0e0 & 3) != 0)
    {
        return 0;
    }
    return 1;
}

/* She is in the player's hands: ordinary control or the Camera Obscura going
 * up, up or coming down, and neither the walking stick (lock 3) nor the
 * game's input (lock 4) locked by a script.  The Camera Obscura is counted so
 * that raising and lowering it over an event camera's walk stays on this
 * camera instead of cutting to the event's shot for the animation. */
int PlayerInHand(const PLYR_WRK *plyr)
{
    if (plyr == nullptr)
    {
        return 0;
    }
    if (plyr->mode != PLYR_MODE_NORMAL && plyr->mode != PLYR_MODE_11)
    {
        return 0;
    }
    if ((plyr->flags & PLYR_FLG_PZL) != 0 || (plyr->_0e0 & 3) != 0)
    {
        return 0;
    }
    return !IsLockTblOn(3) && !IsLockTblOn(4) && !IsPadLocked(0);
}

bool CanRequestRun(const PLYR_WRK *plyr)
{
    return PlayerInOrdinaryControl(plyr) && plyr->mode == PLYR_MODE_NORMAL &&
           plyr->status != 1 && plyr->status != 3 && plyr->status != 4 &&
           PlayerInHand(plyr) && (plyr->flags2 & 0x3c00000) == 0;
}

bool FreeToWalk(const PLYR_WRK *plyr)
{
    // Direction objects have their own up/down run animations. Only the
    // ordinary turn and finder logic needs to exclude those steps.
    return CanRequestRun(plyr) && (plyr->flags2 & 0x3f0) == 0;
}

/* PC fork: CanRequestRun() excludes kind 2/3/4 map objects (flags2
 * 0x3c00000 -- stairs, beams, roof tiles), which stops the L3 run toggle
 * from ever flipping there.  PlyrMoveSpeedCtrl() handles running on those
 * objects (both the held X button and the L3 toggle), so keep every ordinary
 * control check here but let the toggle survive that terrain bit. */
static bool FreeForRunToggle(const PLYR_WRK *plyr)
{
    return PlayerInOrdinaryControl(plyr) && plyr->mode == PLYR_MODE_NORMAL &&
           plyr->status != 1 && plyr->status != 3 && plyr->status != 4 &&
           PlayerInHand(plyr);
}

/* ---- camera geometry ----------------------------------------------------- */

void TargetPivot(float out[3])
{
    const PLYR_WRK *plyr = Player();
    out[0] = plyr->pos[0];
    out[1] = plyr->pos[1] - g_set.height;
    out[2] = plyr->pos[2];
}

/* Positive pitch looks up; Y grows down; yaw as GetTrgtRot's atan2(x, z). */
void Forward(float out[3])
{
    const float cp = cosf(g_pitch);
    out[0] = sinf(g_yaw) * cp;
    out[1] = -sinf(g_pitch);
    out[2] = cosf(g_yaw) * cp;
}

void Shoulder(float out[3])
{
    const float s = (g_set.side_left ? -1.0f : 1.0f) * g_set.side;
    /* Right of the heading: forward (sin, 0, cos) turned a quarter. */
    out[0] = cosf(g_yaw) * s;
    out[1] = 0.0f;
    out[2] = -sinf(g_yaw) * s;
}

void IdealCamera(float out[3])
{
    float pivot[3];
    float shoulder[3];
    float forward[3];

    TargetPivot(pivot);
    Shoulder(shoulder);
    Forward(forward);
    for (int i = 0; i < 3; i++)
    {
        out[i] = pivot[i] + shoulder[i] - forward[i] * g_set.distance;
    }
}

/* How far along `dir` the drawn scenery lets the camera go. */
float FreeAlong(const float from[3], const float dir[3], float length,
                ReiPan_OtsGeomHit *hit)
{
    ReiPan_OtsGeomCast(from, dir, length, kCameraRadius, kThinPiece, hit);
    return hit->distance;
}

/* Fraction of the shoulder offset that stays clear of walls. */
float FreeShoulder(const float from[3], const float offset[3])
{
    const float length = sqrtf(offset[0] * offset[0] + offset[2] * offset[2]);
    if (length <= 0.08f)
    {
        return 1.0f;
    }
    const float dir[3] = {offset[0] / length, 0.0f, offset[2] / length};
    ReiPan_OtsGeomHit hit;
    float free_len = FreeAlong(from, dir, length + kShoulderMargin, &hit);
    if (free_len >= length + kShoulderMargin)
    {
        return 1.0f;
    }
    free_len -= kShoulderMargin;
    return Clamp(free_len / length, 0.0f, 1.0f);
}

/* ---- orbit --------------------------------------------------------------- */

int CanResume(const PLYR_WRK *plyr)
{
    if (!g_resume_valid || plyr != g_pivot_owner)
    {
        return 0;
    }
    if (Dist(plyr->pos, g_resume_pos) > kResumeMaxMove)
    {
        return 0;
    }
    return fabsf(Wrap(plyr->rot[1] - g_resume_facing)) <= Deg(kResumeMaxTurnDeg);
}

void RememberOrbit(const PLYR_WRK *plyr)
{
    memcpy(g_resume_pos, plyr->pos, sizeof(g_resume_pos));
    g_resume_facing = plyr->rot[1];
    g_resume_valid = 1;
}

void Activate()
{
    PLYR_WRK *plyr = Player();
    float     ideal[3];

    if (CanResume(plyr))
    {
        /* Same spot, same facing: carry on with the player's own angle. */
        g_boom_hold = 0;
    }
    else
    {
        g_guide_ticks = 0;
        g_yaw = plyr->rot[1];
        g_pitch = Deg(g_set.rest_pitch_deg);
        ClampPitch();
        g_boom = g_set.distance;
        g_boom_hold = 0;
        g_shoulder_scale = 1.0f;
        g_hide_model = 0;
    }

    TargetPivot(g_pivot);
    g_pivot_valid = 1;
    g_pivot_owner = plyr;
    g_look_idle = kAutoFollowDelay;
    g_recenter = 0;
    g_blend = 0;

    IdealCamera(ideal);
    if (g_last_valid && Dist(g_last_p, ideal) < kBlendMaxDist &&
        Dist(g_last_p, plyr->pos) < kBlendMaxDist)
    {
        g_blend = kBlendTicks;
        memcpy(g_blend_p, g_last_p, sizeof(g_blend_p));
        memcpy(g_blend_i, g_last_i, sizeof(g_blend_i));
    }
}

/* ---- the first-person view ------------------------------------------------ */

/* Where PlyrFinderModeStart() puts the viewfinder's eye: between two joints of
 * her head, a little lower or higher by character. */
float EyeHeight(const PLYR_WRK *plyr)
{
    static const float kOffset[3] = {0.0f, -1.5f, 1.2f};
    const u_char       no = PlyrGetCurNo();
    float              a[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float              b[4] = {0.0f, 0.0f, 0.0f, 1.0f};

    PlyrGetJointPos(0x10, a, nullptr);
    PlyrGetJointPos(4, b, nullptr);
    const float h = (a[1] + b[1]) * 0.5f - plyr->pos[1] + kOffset[no < 3 ? no : 0];
    return h > kEyeHeightMin && h < kEyeHeightMax ? h : kEyeHeightDefault;
}

void ActivateFirstPerson()
{
    PLYR_WRK *plyr = Player();
    float     eye[3];

    if (GetSysWrk()->count - g_finder_tick <= 1u)
    {
        g_pitch = g_finder_pitch;
    }
    else if (!CanResume(plyr))
    {
        g_pitch = 0.0f;
        g_guide_ticks = 0;
    }
    g_yaw = plyr->rot[1];
    ClampPitch();
    g_eye_h = EyeHeight(plyr);
    g_pivot_owner = plyr;
    g_door_prev = plyr->mode == PLYR_MODE_DOOR;
    g_carry_yaw = 0.0f;
    g_recenter = 0;
    g_blend = 0;
    for (int i = 0; i < 3; i++)
    {
        g_carry_pos[i] = 0.0f;
        eye[i] = plyr->pos[i] + (i == 1 ? g_eye_h : 0.0f);
    }
    if (g_last_valid && Dist(g_last_p, eye) < kEyeBlendMaxDist)
    {
        g_blend = kBlendTicks;
        memcpy(g_blend_p, g_last_p, sizeof(g_blend_p));
        memcpy(g_blend_i, g_last_i, sizeof(g_blend_i));
    }
}

/* Follows her body where something other than the look turns it: a door, a
 * script, the Camera Obscura going up. */
void FollowBody(const PLYR_WRK *plyr)
{
    const int   door = plyr->mode == PLYR_MODE_DOOR;
    const float keep = EaseKeep(kDoorEase);

    g_yaw = plyr->rot[1];
    if ((plyr->flags & PLYR_FLG_400000) != 0)
    {
        g_pitch = plyr->finder_pitch;
        ClampPitch();
    }
    if (door)
    {
        /* Her hands are the door's: nothing turns the view, but the mouse is
         * kept, or the pointer would appear while it opens. */
        ReiPan_GameMouseRequestLook();
        g_pitch *= keep;
    }

    if (g_was_active && door != g_door_prev &&
        Dist(g_eye_last_pos, plyr->pos) < kDoorCarryMax)
    {
        for (int i = 0; i < 3; i++)
        {
            g_carry_pos[i] = g_eye_last_pos[i] - plyr->pos[i];
        }
        g_carry_yaw = Wrap(g_eye_last_yaw - g_yaw);
    }
    g_door_prev = door;

    for (int i = 0; i < 3; i++)
    {
        g_carry_pos[i] *= keep;
        g_eye_last_pos[i] = plyr->pos[i] + g_carry_pos[i];
    }
    g_carry_yaw *= keep;
    g_eye_last_yaw = Wrap(g_yaw + g_carry_yaw);
}

void AimGuideFirstPerson(const float eye[3]);

void BuildFirstPerson(float out_p[3], float out_i[3])
{
    const PLYR_WRK *plyr = Player();

    g_eye_h += (EyeHeight(plyr) - g_eye_h) * TickResponse(kEyeHeightEase);

    for (int i = 0; i < 3; i++)
    {
        out_p[i] = g_eye_last_pos[i] + (i == 1 ? g_eye_h : 0.0f);
    }
    if (g_guide_ticks > 0)
    {
        AimGuideFirstPerson(out_p);
    }
    const float cp = cosf(g_pitch);
    const float forward[3] = {sinf(g_eye_last_yaw) * cp, -sinf(g_pitch),
                              cosf(g_eye_last_yaw) * cp};
    for (int i = 0; i < 3; i++)
    {
        out_i[i] = out_p[i] + forward[i] * kLookDistance;
    }

    g_debug.boom = 0.0f;
    g_debug.allowed = 0.0f;
    g_debug.requested = 0.0f;
    g_debug.pieces = 0;
    g_debug.pieces_tested = 0;
    g_debug.triangles_tested = 0;
    g_debug.hit = 0;
}

int UpdateLook()
{
    const bool  eyes = FirstPerson();
    const float yaw_speed =
        Deg(eyes ? kEyeStickYawDeg / kGameTicksPerDiscFrame : kStickYawDeg);
    const float pitch_speed =
        Deg(eyes ? kEyeStickPitchDeg / kGameTicksPerDiscFrame : kStickPitchDeg);
    u_char x = 0x80;
    u_char y = 0x80;
    int    moved = 0;

    if (!IsPadLocked(0))
    {
        /* The right stick, always.  Walking is the left stick whatever the
         * options say (GetStickRaw 2); the "Analog stick" option only swaps
         * which stick aims and which steps inside the viewfinder (modes 5
         * and 6), so following it here would put the camera on the walking
         * stick. */
        GetStickRaw(4, &x, &y);
    }

    float       yaw_in = StickAxis(x);
    float       pitch_in = StickAxis(y);
    if (eyes)
    {
        yaw_in *= fabsf(yaw_in);
        pitch_in *= fabsf(pitch_in);
    }
    const int   invert = (GetOptionWrk()->now.b09 == 1) != (g_set.invert_y != 0);

    if (yaw_in != 0.0f)
    {
        g_yaw += yaw_in * yaw_speed * g_set.sensitivity * g_set.stick_yaw_speed;
        moved = 1;
    }
    if (pitch_in != 0.0f)
    {
        /* Stick up is below centre: look up, unless either the game's
         * "Point of view" inversion or this camera's is on. */
        pitch_in = -pitch_in;
        if (invert)
        {
            pitch_in = -pitch_in;
        }
        g_pitch += pitch_in * pitch_speed * g_set.sensitivity * g_set.stick_pitch_speed;
        moved = 1;
    }

    /* The mouse, MikuPan's way: its own sensitivity times the look speed. */
    ReiPan_GameMouseRequestLook();
    float mouse_yaw = 0.0f;
    float mouse_pitch = 0.0f;
    if (ReiPan_GameMouseLook(&mouse_yaw, &mouse_pitch))
    {
        g_yaw += mouse_yaw * g_set.sensitivity;
        g_pitch += (invert ? -mouse_pitch : mouse_pitch) * g_set.sensitivity;
        moved = 1;
    }

    g_yaw = Wrap(g_yaw);
    ClampPitch();

    if (moved)
    {
        g_movement.following = false;
        g_look_idle = 0;
        g_recenter = 0;
    }
    else if (g_look_idle < 100000)
    {
        g_look_idle++;
    }
    return moved;
}

bool UpdateQuickTurn(int looked)
{
    if (looked || (pad_wrk[0].trg & kPadR3))
    {
        g_movement.turn_ticks = 0;
        g_movement.hold_direction = false;
    }
    if (!g_movement.turn_ticks)
        return false;

    --g_movement.turn_ticks;
    const float t = 1.0f - (float)g_movement.turn_ticks / kQuickTurnTicks;
    g_yaw = Wrap(g_movement.turn_start + kPi * t * t * (3.0f - 2.0f * t));
    g_pitch += (Deg(g_set.rest_pitch_deg) - g_pitch) * TickResponse(0.36f);
    g_look_idle = 0;
    g_guide_ticks = 0;
    return true;
}

void UpdateRecenter(const PLYR_WRK *plyr)
{
    if (!IsPadLocked(0) && (pad_wrk[0].trg & kPadR3) != 0)
    {
        g_recenter = 1;
    }
    if (!g_recenter)
    {
        return;
    }
    const float delta = Wrap(plyr->rot[1] - g_yaw);
    g_movement.following = g_movement.move_input != 10.0f;
    g_yaw = Wrap(g_yaw + delta * TickResponse(kRecenterRate));
    g_pitch += (Deg(g_set.rest_pitch_deg) - g_pitch) * TickResponse(kRecenterRate);
    ClampPitch();
    if (fabsf(delta) < Deg(0.5f) && fabsf(Deg(g_set.rest_pitch_deg) - g_pitch) < Deg(0.5f))
    {
        g_recenter = 0;
    }
}

void AutoFollow(const PLYR_WRK *plyr)
{
    if (!g_set.auto_follow || g_recenter || g_guide_ticks > 0 || g_movement.hold_direction ||
        g_look_idle < kAutoFollowDelay)
    {
        return;
    }
    /* Only while she actually walks, and not while she turns round, or the
     * camera would chase the turn. */
    const float moved = sqrtf(plyr->move_last[0] * plyr->move_last[0] +
                              plyr->move_last[2] * plyr->move_last[2]);
    if (moved < 0.03f / kGameTicksPerDiscFrame || (plyr->flags2 & 0x3f800) != 0)
    {
        return;
    }
    const float delta = Wrap(plyr->rot[1] - g_yaw);
    /* Walking towards the camera is a choice; leave it alone. */
    if (fabsf(delta) > Deg(135.0f))
    {
        return;
    }
    g_movement.following = g_movement.move_input != 10.0f;
    g_yaw = Wrap(g_yaw + delta * TickResponse(kAutoFollowRate));
}

/* ---- the Scare camera ------------------------------------------------------ */

/* BuildCamera raises the look target after placing the camera on its boom. */
float ViewPitch(float pitch)
{
    if (g_set.target_height == 0.0f)
        return pitch;
    return atan2f(sinf(pitch) + g_set.target_height / kLookDistance, cosf(pitch));
}

float LookPitch(float pitch)
{
    return FirstPerson() ? pitch : ViewPitch(pitch);
}

/* Keep the subject of this shot even if the scripted camera pans away. */
void StartGuide(const float target[3])
{
    memcpy(g_guide_target, target, sizeof(g_guide_target));
    g_guide_ticks = kGuideTicks;
}

void UpdateGuide(int player_looked)
{
    if (g_guide_ticks <= 0)
    {
        return;
    }
    if (player_looked || g_recenter || (pad_wrk[0].trg & kPadR3))
    {
        g_guide_ticks = 0;
        return;
    }
    // The first collision pass decides visibility and supplies the first yaw.
    if (g_guide_ticks < kGuideTicks)
        g_yaw = Wrap(g_yaw + Wrap(g_guide_yaw - g_yaw) * TickResponse(kGuideRate));
}

/* Use this tick's resolved eye, including pivot smoothing, shoulder clearance,
 * boom hold/recovery and floor/ceiling clamps. Adjust the sight line here and
 * let the next collision pass place the boom at the new pitch. */
void AimGuide(const float eye[3], const float shoulder[3], float allowed)
{
    const float dx = g_guide_target[0] - g_pivot[0];
    const float dz = g_guide_target[2] - g_pivot[2];
    const float distance = sqrtf(dx * dx + dz * dz);
    if (distance < kGuideMinDist)
    {
        g_guide_ticks = 0;
        return;
    }
    // Resolve the lateral offset of the shoulder along the new heading.
    const float side = (shoulder[0] - g_pivot[0]) * cosf(g_yaw) -
                       (shoulder[2] - g_pivot[2]) * sinf(g_yaw);
    g_guide_yaw = atan2f(dx, dz) - asinf(Clamp(side / distance, -1.0f, 1.0f));
    const float eye_dx = g_guide_target[0] - eye[0];
    const float eye_dz = g_guide_target[2] - eye[2];
    const float yaw_error = fabsf(Wrap(atan2f(eye_dx, eye_dz) - g_yaw));
    const float horizontal = hypotf(eye_dx, eye_dz);
    const float aim = atan2f(eye[1] - g_guide_target[1], horizontal);
    if (g_guide_ticks == kGuideTicks)
    {
        const float fov = ViewFov();
        if (yaw_error < fov * kGuideVisibleYaw &&
            fabsf(aim - LookPitch(g_pitch)) < fov * kGuideVisiblePitch)
        {
            g_guide_ticks = 0;
            return;
        }
        g_look_idle = 0;
    }

    // Invert ViewPitch for the angle from the resolved eye to the subject.
    const float pitch = FirstPerson()
                            ? aim
                            : aim - asinf(g_set.target_height / kLookDistance * cosf(aim));
    g_pitch += (Clamp(pitch, PitchMin(), PitchMax()) - g_pitch) * TickResponse(kGuideRate);
    ClampPitch();
    g_guide_ticks--;
    if (g_blend == 0 && g_boom_hold == 0 && fabsf(allowed - g_boom) < 0.05f &&
        fabsf(Wrap(g_guide_yaw - g_yaw)) < Deg(kGuideDoneDeg) &&
        yaw_error < Deg(kGuideDoneDeg) && fabsf(aim - LookPitch(g_pitch)) < Deg(kGuideDoneDeg))
    {
        g_guide_ticks = 0;
    }
}

/* First person turns towards the subject from her own eye, without a shoulder
 * offset or a boom to collide. */
void AimGuideFirstPerson(const float eye[3])
{
    const float dx = g_guide_target[0] - eye[0];
    const float dz = g_guide_target[2] - eye[2];
    const float distance = sqrtf(dx * dx + dz * dz);
    if (distance < kGuideMinDist)
    {
        g_guide_ticks = 0;
        return;
    }
    g_guide_yaw = atan2f(dx, dz);
    const float aim = atan2f(eye[1] - g_guide_target[1], distance);
    if (g_guide_ticks == kGuideTicks)
    {
        const float fov = ViewFov();
        if (fabsf(Wrap(g_guide_yaw - g_yaw)) < fov * kGuideVisibleYaw &&
            fabsf(aim - g_pitch) < fov * kGuideVisiblePitch)
        {
            g_guide_ticks = 0;
            return;
        }
        g_look_idle = 0;
    }
    g_pitch += (Clamp(aim, PitchMin(), PitchMax()) - g_pitch) * TickResponse(kGuideRate);
    ClampPitch();
    g_guide_ticks--;
    if (g_blend == 0 && fabsf(Wrap(g_guide_yaw - g_yaw)) < Deg(kGuideDoneDeg) &&
        fabsf(aim - g_pitch) < Deg(kGuideDoneDeg))
    {
        g_guide_ticks = 0;
    }
}

/* Notes each new event shot -- an event camera starting, or cutting within
 * the event -- for Guided to look towards once this camera holds the screen. */
void WatchEventShot()
{
    if (g_game_camera != REIPAN_OTS_CAM_EVENT)
    {
        g_event_prev = 0;
        g_guide_pending = 0;
        return;
    }
    const float *pos = g_stock_cam.matCoord[3];
    if (!g_event_prev || Dist(pos, g_event_last_pos) > kEventCutDist)
    {
        g_guide_ticks = 0;
        g_guide_pending = 1;
    }
    memcpy(g_event_last_pos, pos, sizeof(g_event_last_pos));
    g_event_prev = 1;
}

/* ---- build --------------------------------------------------------------- */

void BuildCamera(float out_p[3], float out_i[3])
{
    const PLYR_WRK *plyr = Player();
    float           target[3];
    float           shoulder[3];
    float           forward[3];
    float           back[3];
    float           start[3];

    TargetPivot(target);

    /* Ease the pivot so the camera lags a touch behind, but snap when the
     * player is moved a long way at once. */
    const float follow = 1.0f - Clamp(g_set.smoothing, 0.0f, 0.8f);
    if (!g_pivot_valid || g_pivot_owner != plyr ||
        Dist(g_pivot, target) > kPivotSnap)
    {
        memcpy(g_pivot, target, sizeof(g_pivot));
        g_pivot_valid = 1;
        g_pivot_owner = plyr;
    }
    else
    {
        for (int i = 0; i < 3; i++)
        {
            g_pivot[i] += (target[i] - g_pivot[i]) * follow;
        }
    }

    Shoulder(shoulder);
    Forward(forward);
    for (int i = 0; i < 3; i++)
    {
        back[i] = -forward[i];
    }

    const int collide = g_set.collision && ReiPan_OtsGeomPieceCount() > 0;

    /* The shoulder offset eases towards the clear fraction, quickly in and
     * slowly out; the camera uses whichever is smaller, so it is clear of
     * the wall yet never pops back out. */
    {
        const float scale_target =
            collide ? FreeShoulder(g_pivot, shoulder) : 1.0f;
        g_shoulder_scale += (scale_target - g_shoulder_scale) *
                            TickResponse(scale_target < g_shoulder_scale ? kShoulderPullRate
                                                                         : kShoulderEaseOut);
        g_shoulder_scale = Clamp(g_shoulder_scale, 0.0f, 1.0f);
        const float scale =
            g_shoulder_scale < scale_target ? g_shoulder_scale : scale_target;
        for (int i = 0; i < 3; i++)
        {
            start[i] = g_pivot[i] + shoulder[i] * scale;
        }
    }

    float             allowed = g_set.distance;
    ReiPan_OtsGeomHit hit{};
    if (collide)
    {
        allowed = FreeAlong(start, back, allowed, &hit);
        if (allowed < g_set.distance)
        {
            allowed -= kGeomMargin;
        }
        allowed = allowed < 0.0f ? 0.0f : allowed;
    }

    if (g_boom > allowed)
    {
        /* Never let the camera end up behind a wall. */
        g_boom = allowed;
        g_boom_hold = kBoomHoldTicks;
    }
    else if (g_boom_hold > 0)
    {
        g_boom_hold--;
    }
    else
    {
        g_boom += (allowed - g_boom) * TickResponse(kBoomEaseOut);
    }

    for (int i = 0; i < 3; i++)
    {
        out_p[i] = start[i] + back[i] * g_boom;
    }

    /* Above the floor and under the ceiling whatever the pitch. */
    out_p[1] = Clamp(out_p[1], plyr->pos[1] - kMaxHeight,
                     plyr->pos[1] - kMinHeight);

    if (g_guide_ticks > 0)
    {
        AimGuide(out_p, start, allowed);
        Forward(forward);
    }

    for (int i = 0; i < 3; i++)
    {
        out_i[i] = out_p[i] + forward[i] * kLookDistance;
    }
    out_i[1] -= g_set.target_height;

    /* How far the camera is from her body's axis, if it is level with her. */
    float body_distance = 1.0e9f;
    {
        const float above = plyr->pos[1] - out_p[1];
        if (above > -kCameraRadius && above < kBodyHeight + kCameraRadius)
        {
            const float dx = out_p[0] - plyr->pos[0];
            const float dz = out_p[2] - plyr->pos[2];
            body_distance = sqrtf(dx * dx + dz * dz);
        }
    }
    if (g_boom < kHideModelBoom || body_distance < kHideBodyRadius)
    {
        g_hide_model = 1;
    }
    else if (g_boom > kShowModelBoom && body_distance > kShowBodyRadius)
    {
        g_hide_model = 0;
    }

    g_debug.boom = g_boom;
    g_debug.allowed = allowed;
    g_debug.requested = g_set.distance;
    g_debug.pieces = ReiPan_OtsGeomPieceCount();
    g_debug.pieces_tested = hit.pieces_tested;
    g_debug.triangles_tested = hit.triangles_tested;
    g_debug.hit = hit.hit;
    memcpy(g_debug.hit_size, hit.hit_size, sizeof(g_debug.hit_size));
}

void ApplyBlend(float p[3], float t_i[3])
{
    g_blend_hide = 0;
    if (g_blend <= 0)
    {
        return;
    }
    float t = (float)g_blend / (float)kBlendTicks;
    t = t * t;
    for (int i = 0; i < 3; i++)
    {
        p[i] += (g_blend_p[i] - p[i]) * t;
        t_i[i] += (g_blend_i[i] - t_i[i]) * t;
    }
    g_blend_hide = Dist(p, g_pivot) < 8.0f;
    g_blend--;
}

void UpdateMoveReference(float stock_yaw, float direction)
{
    const int   source = g_active ? 0 : 1;
    const float reference = g_active ? g_yaw : stock_yaw;
    const u_int now = GetSysWrk()->count;
    const bool continuous = direction != 10.0f && now - g_move_tick == 1u;
    if (continuous && !g_active && g_move_src_prev == 0 &&
        g_game_camera == REIPAN_OTS_CAM_EVENT)
    {
        g_move_latched = 1;
        g_cut_tick = now;
    }
    if (!continuous || g_active || now - g_cut_tick >= kCutHoldTicks ||
        fabsf(Wrap(direction - g_cut_input)) > Deg(8.0f))
    {
        g_move_latched = 0;
    }
    if (!g_move_latched && !g_movement.following)
    {
        g_move_ref = g_movement.hold_direction ? g_movement.turn_start : reference;
    }
    if (!g_move_latched)
        g_cut_input = direction;
    g_move_tick = now;
    g_move_src_prev = direction == 10.0f ? -1 : source;
}

} // namespace

extern "C" {

void ReiPan_OverShoulderDefaults(ReiPan_OverShoulderSettings *out)
{
    out->enabled = 0;
    out->first_person = 0;
    out->side_left = 0;
    out->collision = 1;
    out->auto_follow = 1;
    out->invert_y = 0;
    out->scare_camera = REIPAN_OTS_SCARE_GUIDED;
    out->distance = 25.0f;
    out->height = 26.0f;
    out->side = 3.5f;
    out->fov_deg = 60.0f;
    out->first_person_fov = 60.0f;
    out->sensitivity = 1.0f;
    out->smoothing = 0.3f;
    out->quick_turn = 0;
    out->l3_run = 0;
    out->turn_speed_deg = kDefaultTurnDeg;
    out->rest_pitch_deg = kDefaultPitchDeg;
    out->stick_yaw_speed = 1.0f;
    out->stick_pitch_speed = 1.0f;
    out->target_height = 0.0f;
}

void ReiPan_OverShoulderGetSettings(ReiPan_OverShoulderSettings *out)
{
    EnsureSettings();
    *out = g_set;
}

void ReiPan_OverShoulderSetSettings(const ReiPan_OverShoulderSettings *in)
{
    EnsureSettings();
    ReiPan_OverShoulderSettings s = *in;
    s.enabled = s.enabled ? 1 : 0;
    s.first_person = s.first_person ? 1 : 0;
    s.side_left = s.side_left ? 1 : 0;
    s.collision = s.collision ? 1 : 0;
    s.auto_follow = s.auto_follow ? 1 : 0;
    s.invert_y = s.invert_y ? 1 : 0;
    if (s.scare_camera < 0 || s.scare_camera >= REIPAN_OTS_SCARE_COUNT)
    {
        s.scare_camera = REIPAN_OTS_SCARE_GUIDED;
    }
    s.distance = Clamp(isfinite(s.distance) ? s.distance : 25.0f, 10.0f, 45.0f);
    s.height = Clamp(isfinite(s.height) ? s.height : 26.0f, 10.0f, 32.0f);
    s.side = Clamp(isfinite(s.side) ? s.side : 3.5f, 0.0f, 12.0f);
    s.fov_deg = Clamp(isfinite(s.fov_deg) ? s.fov_deg : 60.0f, 35.0f, 80.0f);
    s.first_person_fov =
        Clamp(isfinite(s.first_person_fov) ? s.first_person_fov : 60.0f, 45.0f, 90.0f);
    s.sensitivity =
        Clamp(isfinite(s.sensitivity) ? s.sensitivity : 1.0f, 0.25f, 3.0f);
    s.smoothing = Clamp(isfinite(s.smoothing) ? s.smoothing : 0.3f, 0.0f, 0.8f);
    s.quick_turn = s.quick_turn ? 1 : 0;
    if (s.l3_run < 0 || s.l3_run > 2)
        s.l3_run = 0;
    s.turn_speed_deg = Clamp(isfinite(s.turn_speed_deg) ? s.turn_speed_deg : kDefaultTurnDeg, 1.0f, 30.0f);
    s.rest_pitch_deg = Clamp(isfinite(s.rest_pitch_deg) ? s.rest_pitch_deg : kDefaultPitchDeg,
                             kPitchMinDeg, kPitchMaxDeg);
    s.stick_yaw_speed = Clamp(isfinite(s.stick_yaw_speed) ? s.stick_yaw_speed : 1.0f, 0.1f, 3.0f);
    s.stick_pitch_speed = Clamp(isfinite(s.stick_pitch_speed) ? s.stick_pitch_speed : 1.0f, 0.1f, 3.0f);
    s.target_height = Clamp(isfinite(s.target_height) ? s.target_height : 0.0f, -10.0f, 10.0f);
    if (s.quick_turn != g_set.quick_turn || s.l3_run != g_set.l3_run)
        g_movement = {};
    ReiPan_OverShoulderSetEnabled(s.enabled);
    if (s.first_person != g_set.first_person)
    {
        /* The other view starts afresh, not from this one's angle. */
        g_active = 0;
        g_was_active = 0;
        g_resume_valid = 0;
        g_guide_ticks = 0;
        g_hide_model = 0;
        g_blend_hide = 0;
        g_recenter = 0;
        g_movement = {};
        g_move_latched = 0;
        g_move_src_prev = -1;
    }
    g_set = s;
}

int ReiPan_OverShoulderEnabled(void)
{
    EnsureSettings();
    return g_set.enabled;
}

int ReiPan_OverShoulderFinderKeepFacing(void)
{
    const PLYR_WRK *plyr = Player();
    return g_set.enabled && g_active && g_game_camera == REIPAN_OTS_CAM_MAP &&
           plyr != nullptr && g_pivot_owner == plyr &&
           GetSysWrk()->count - g_ctrl_tick <= 1u && FreeToWalk(plyr);
}

void ReiPan_OverShoulderSetEnabled(int enabled)
{
    EnsureSettings();
    enabled = enabled ? 1 : 0;
    if (enabled && !g_set.enabled)
    {
        g_was_active = 0;
        g_resume_valid = 0;
        g_move_latched = 0;
        g_move_src_prev = -1;
    }
    g_set.enabled = enabled;
    if (!enabled)
    {
        g_finder_sync_owner = nullptr;
        g_movement = {};
        g_active = 0;
        g_was_active = 0;
        g_hide_model = 0;
        g_blend_hide = 0;
    }
}

static void SyncFinderFacingOnEntry(const PLYR_WRK *plyr)
{
    if (g_finder_sync_owner == nullptr)
        return;

    if (!g_set.enabled || plyr == nullptr || plyr != g_finder_sync_owner ||
        !PlayerInHand(plyr) || plyr->mode != PLYR_MODE_NORMAL ||
        plyr->status == 1 || plyr->status == 3)
    {
        g_finder_sync_owner = nullptr;
        return;
    }

    const u_long flags = plyr->flags;
    if ((flags & PLYR_FLG_400000) != 0)
    {
        /* The normal raise can run with either no camera note or the room
         * camera note. Keep the request through both cases, but never carry it
         * through a special camera. */
        if (g_game_camera == REIPAN_OTS_CAM_NONE || g_game_camera == REIPAN_OTS_CAM_MAP)
            return;
        g_finder_sync_owner = nullptr;
        return;
    }

    if ((flags & PLYR_FLG_800000) != 0 && g_game_camera == REIPAN_OTS_CAM_FINDER)
    {
        /* Keep this current while the stock finder owns the screen. Its aim
         * code can change rot[1] after the entry call. */
        g_yaw = Wrap(plyr->rot[1]);
        return;
    }

    if ((flags & PLYR_FLG_1000000) != 0 && g_game_camera == REIPAN_OTS_CAM_MAP)
    {
        /* Normal lowering has already restored hold_yaw for the status-4
         * attacker animation by the time CameraMain reaches us. */
        g_yaw = Wrap(plyr->rot[1]);
    }
    g_finder_sync_owner = nullptr;
}

void ReiPan_OverShoulderBeginFrame(void)
{
    EnsureSettings();

    /* The scenery drawn last frame is what the camera collides with now. */
    ReiPan_OtsGeomNextFrame();
    ReiPan_OtsGeomSetEnabled(g_set.enabled && g_set.collision && !g_set.first_person);

    GRA3DCAMERA *cam = gra3dGetCamera();

    /* What is on screen now, for a blend into this camera. */
    memcpy(g_last_p, cam->matCoord[3], sizeof(g_last_p));
    memcpy(g_last_i, cam->vTarget, sizeof(g_last_i));
    g_last_valid = 1;

    /* Put the game's own camera back, so its cameras that ease from where
     * they were ease from their own shot and not from ours.  Only straight
     * after a frame this camera replaced: if anything else drove the camera
     * in between (a cutscene, a menu's model view), that is the state to
     * keep. */
    const u_int tick = GetSysWrk()->count;
    if (g_overrode && g_stock_valid && tick - g_overrode_tick <= 1u)
    {
        const float keep_old[4] = {cam->vPositionOld[0], cam->vPositionOld[1],
                                   cam->vPositionOld[2], cam->vPositionOld[3]};
        *cam = g_stock_cam;
        memcpy(cam->vPositionOld, keep_old, sizeof(keep_old));
        gra3dApplyCamera(nullptr, 0, 0);
    }
    g_overrode = 0;

    g_was_active = g_active;
    g_active = 0;
    g_game_camera = REIPAN_OTS_CAM_NONE;
}

void ReiPan_OverShoulderNoteCamera(int which)
{
    g_game_camera = which;
}

const char *ReiPan_OverShoulderCameraName(int which)
{
    static const char *const kNames[REIPAN_OTS_CAM_COUNT] = {
        "none", "room camera", "event camera", "pinned target", "crawl view",
        "peep view", "Camera Obscura", "stance camera", "damage/death shot",
        "tattoo event", "ladder",
    };
    return which >= 0 && which < REIPAN_OTS_CAM_COUNT ? kNames[which] : "?";
}

void ReiPan_OverShoulderCameraCtrl(void)
{
    EnsureSettings();

    GRA3DCAMERA *cam = gra3dGetCamera();
    PLYR_WRK    *plyr = Player();

    /* The game's own shot of this frame, to put back next frame. */
    g_stock_cam = *cam;
    g_stock_valid = 1;

    g_debug.active = 0;
    g_debug.over_event = 0;
    g_debug.guiding = 0;
    g_debug.game_camera = g_game_camera;
    g_ctrl_tick = GetSysWrk()->count;

    SyncFinderFacingOnEntry(plyr);

    /* Each change of the game's camera while this one is on, in the log, so
     * a place where it does not take over can be told apart from the rest. */
    if (g_set.enabled && g_game_camera != g_logged_camera)
    {
        ReiPan_LogPrintf("[camera] %s: the game's camera is now the %s%s\n",
                         g_set.first_person ? "first person" : "over-the-shoulder",
                         ReiPan_OverShoulderCameraName(g_game_camera),
                         g_game_camera == REIPAN_OTS_CAM_MAP ? " (replaced)" : "");
        g_logged_camera = g_game_camera;
    }

    if (g_game_camera == REIPAN_OTS_CAM_FINDER && plyr != nullptr)
    {
        g_finder_tick = g_ctrl_tick;
        g_finder_pitch = plyr->finder_pitch;
    }

    if (PlayerInHand(plyr))
    {
        if (g_walk_free_ticks < 100000)
        {
            g_walk_free_ticks++;
        }
    }
    else
    {
        g_walk_free_ticks = 0;
    }

    /* The room's camera always; an event camera while she has been free to
     * walk for a moment, unless the player wants the game's shot. */
    WatchEventShot();
    /* The door shot stays active until the player leaves its rectangle.
     * Give control back as soon as she can walk, without guiding her back. */
    const int through_door = FirstPerson() && MapDoorIdGet() >= 0 &&
                             MapDoorModeGet() != MAP_DOOR_MODE_AFT;
    const int door_shot = g_game_camera == REIPAN_OTS_CAM_EVENT &&
                          (through_door || (MapDoorModeIsOpen() && PlayerInHand(plyr)));
    if (door_shot)
    {
        g_guide_pending = 0;
    }
    const int over_event = !door_shot && g_game_camera == REIPAN_OTS_CAM_EVENT &&
                           g_set.scare_camera != REIPAN_OTS_SCARE_ORIGINAL &&
                           g_walk_free_ticks >= kEventFreeTicks;
    if (!g_set.enabled || !over_event || g_set.scare_camera != REIPAN_OTS_SCARE_GUIDED)
    {
        g_guide_ticks = 0;
    }
    if (!g_set.enabled || plyr == nullptr ||
        (g_game_camera != REIPAN_OTS_CAM_MAP && !over_event && !door_shot))
    {
        g_movement = {};
        g_was_active = 0;
        return;
    }
    g_debug.over_event = over_event;

    if (!g_was_active || g_pivot_owner != plyr)
    {
        g_movement = {};
        g_move_latched = 0;
        g_move_src_prev = -1;
        if (FirstPerson())
        {
            ActivateFirstPerson();
        }
        else
        {
            Activate();
        }
    }
    g_active = 1;

    /* Guided: the event shot's subject, once a shot, from where the game's
     * own camera was aiming this tick. */
    if (over_event && g_guide_pending)
    {
        if (g_set.scare_camera == REIPAN_OTS_SCARE_GUIDED)
        {
            StartGuide(g_stock_cam.vTarget);
        }
        g_guide_pending = 0;
    }

    // Menu phases can keep CameraMain running while skipping PlayerMain.
    if (!g_movement.sampled || !FreeToWalk(plyr))
        ResetMovementSample();
    g_movement.sampled = false;
    if (FirstPerson())
    {
        /* The look itself is ReiPan_FirstPersonLook(), before she moves, so
         * her body, the torch and the view turn in the same tick. */
        FollowBody(plyr);
    }
    else if (PlayerInOrdinaryControl(plyr))
    {
        const int looked = UpdateLook();
        if (!UpdateQuickTurn(looked))
        {
            UpdateRecenter(plyr);
            UpdateGuide(looked);
            AutoFollow(plyr);
        }
    }
    else
    {
        UpdateGuide(0);
        if (g_look_idle < 100000)
        {
            g_look_idle++;
        }
    }
    float p[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float t[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    if (FirstPerson())
    {
        BuildFirstPerson(p, t);
    }
    else
    {
        BuildCamera(p, t);
    }
    g_debug.guiding = g_guide_ticks > 0;
    ApplyBlend(p, t);

    /* The sound listener's velocity is taken from the camera's last
     * position; that is ours, not the stock shot put back this frame. */
    const float old[4] = {g_last_p[0], g_last_p[1], g_last_p[2], 1.0f};
    gra3dcamSetPosition(p);
    memcpy(cam->vPositionOld, old, sizeof(old));
    gra3dcamSetTarget(t, 1);
    gra3dcamSetRoll(0.0f);
    // The slider is a vertical angle in display space. Convert it to the
    // game's lens angle without changing the stock camera's aspect fields.
    gra3dcamSetFov(2.0f * atanf(cam->fAspectY * tanf(0.5f * ViewFov())));
    gra3dApplyCamera(nullptr, 1, 1);

    RememberOrbit(plyr);
    g_overrode = 1;
    g_overrode_tick = GetSysWrk()->count;

    g_debug.active = 1;
    g_debug.yaw_deg = g_yaw * 180.0f / kPi;
    g_debug.pitch_deg = g_pitch * 180.0f / kPi;
}

void ReiPan_OverShoulderEndFrame(void)
{
    memcpy(g_end_pos, gra3dGetCamera()->matCoord[3], sizeof(g_end_pos));
}

int ReiPan_OverShoulderActive(void)
{
    return g_active;
}

// PlayerMain sees the door unlock one tick before CameraMain takes over.
// Use the exit facing immediately so the cut cannot latch the entry yaw.
static bool ResumingAtDoor()
{
    return !g_active && MapDoorModeIsOpen() && PlayerInHand(Player());
}

int ReiPan_OverShoulderOwnsMovement(void)
{
    EnsureSettings();
    return g_set.enabled && (g_active || ResumingAtDoor()) && PlayerInOrdinaryControl(Player());
}

int ReiPan_OverShoulderMovement(float direction)
{
    const PLYR_WRK *plyr = Player();
    if (!g_active || g_pivot_owner != plyr || !FreeForRunToggle(plyr) || GetSysWrk()->count - g_ctrl_tick > 1u)
    {
        ResetMovementSample();
        return 0;
    }

    g_movement.sampled = true;
    const bool moving = direction != 10.0f;
    if (!moving || g_guide_ticks > 0 || fabsf(Wrap(direction - g_movement.move_input)) > Deg(35.0f))
        g_movement.following = false;
    if (!g_movement.following)
        g_movement.move_input = direction;

    if (!g_set.quick_turn && !g_set.l3_run)
        return 0;
    if (IsLockTblOn(5))
    {
        g_movement.run_toggle = false;
        g_movement.was_backward = false;
        g_movement.hold_direction = false;
        g_movement.turn_ticks = 0;
        return 0;
    }
    const bool backward = moving && (plyr->flags2 & 0x3f0) == 0 && fabsf(direction) >= Deg(135.0f);
    if (!moving || fabsf(Wrap(direction - g_movement.turn_input)) > Deg(35.0f))
        g_movement.hold_direction = false;

    // Back must already be held. Keep its world heading as the camera turns.
    const PAD_WRK &pad = pad_wrk[0];
    if (!FirstPerson() && g_set.quick_turn && backward && g_movement.was_backward && !g_movement.turn_ticks &&
        !g_movement.hold_direction && !g_move_latched && (pad.trg & pad_key[PAD_KEY_02]))
    {
        g_movement.turn_start = g_yaw;
        g_movement.following = false;
        g_movement.turn_input = direction;
        g_movement.hold_direction = true;
        g_movement.turn_ticks = kQuickTurnTicks;
        g_recenter = 0;
        g_guide_pending = 0;
    }
    g_movement.was_backward = backward;

    if (!moving)
    {
        g_movement.run_toggle = false;
        return 0;
    }
    // Reserve L3 chords without cancelling a run already toggled on.
    if ((pad.held & kPadL3) && (pad.held & (kPadR3 | kPadL1 | kPadStart)))
        return 0;
    if (g_set.l3_run == 2 && (pad.trg & kPadL3))
        g_movement.run_toggle = !g_movement.run_toggle;
    return g_movement.run_toggle || (g_set.l3_run == 1 && (pad.held & kPadL3));
}

float ReiPan_OverShoulderTurnLimit(void)
{
    if (g_active && FreeToWalk(Player()) && g_set.turn_speed_deg != kDefaultTurnDeg)
        return Deg(g_set.turn_speed_deg);
    return 0.16929692f;
}

int ReiPan_OverShoulderMoveYaw(float stock_yaw, float direction, float *yaw)
{
    EnsureSettings();
    if (!g_set.enabled)
    {
        g_move_latched = 0;
        g_move_src_prev = -1;
        return 0;
    }
    if (ResumingAtDoor())
    {
        g_resume_valid = 0;
        g_move_src_prev = -1;
        g_move_latched = 0;
        g_move_ref = Player()->rot[1];
        *yaw = g_move_ref;
        return 1;
    }
    UpdateMoveReference(stock_yaw, direction);
    if (!g_active && !g_move_latched)
    {
        return 0;
    }
    *yaw = g_move_ref;
    return 1;
}

void ReiPan_OverShoulderFinderStart(float *facing, float *pitch, int from_gamepad)
{
    g_finder_sync_owner = nullptr;
    if (!g_set.enabled || !g_active || facing == nullptr || pitch == nullptr)
    {
        return;
    }
    if (from_gamepad)
    {
        g_finder_sync_owner = Player();
    }
    else
    {
        *facing = g_yaw;
    }
    /* The viewfinder's own range is -60..60 degrees. */
    const float limit = Deg(FirstPerson() ? kEyePitchDeg : 45.0f);
    *pitch = Clamp(FirstPerson() ? g_pitch : ViewPitch(g_pitch), -limit, limit);
}

/* A cutscene draws her through the same calls without CameraMain() running, so
 * g_active alone may be stale: the camera also has to be where it was left. */
int ReiPan_OverShoulderHidePlayer(void)
{
    return g_active &&
           memcmp(g_end_pos, gra3dGetCamera()->matCoord[3], sizeof(g_end_pos)) == 0 &&
           (FirstPerson() || g_hide_model || g_blend_hide);
}

int ReiPan_FirstPersonWalks(void)
{
    return FirstPerson() && ReiPan_OverShoulderOwnsMovement();
}

void ReiPan_FirstPersonLook(float direction)
{
    PLYR_WRK *plyr = Player();

    g_yaw = plyr->rot[1];
    if (!IsLockTblOn(3) && !IsLockTblOn(4))
    {
        const int looked = UpdateLook();
        if (!IsPadLocked(0) && (pad_wrk[0].trg & kPadR3) != 0)
        {
            g_recenter = 1;
        }
        if (g_recenter)
        {
            g_pitch += (0.0f - g_pitch) * TickResponse(kRecenterRate);
            g_recenter = fabsf(g_pitch) > Deg(0.5f) ? 1 : 0;
        }
        UpdateGuide(looked);
        plyr->rot[1] = g_yaw;
    }

    /* Should an event's shot cut in, the held stick keeps this heading. */
    UpdateMoveReference(g_yaw, direction);
}

int ReiPan_FirstPersonView(float *pitch, float *yaw)
{
    if (!FirstPerson() || !ReiPan_OverShoulderHidePlayer())
    {
        return 0;
    }
    if (pitch != nullptr)
    {
        *pitch = g_pitch;
    }
    if (yaw != nullptr)
    {
        *yaw = Player()->rot[1];
    }
    return 1;
}

void ReiPan_OverShoulderGetDebug(ReiPan_OverShoulderDebug *out)
{
    *out = g_debug;
    out->ticks_since = (int)(GetSysWrk()->count - g_ctrl_tick);
}

}
