#ifndef REIPAN_OVER_SHOULDER_H
#define REIPAN_OVER_SHOULDER_H

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The over-the-shoulder camera: an optional modern third-person camera in
 * place of the game's fixed room angles, ported from MikuPan's.
 *
 * It follows the player from behind and beside her; the right stick orbits
 * it, R3 brings it back behind her, and the left stick walks the way it is
 * pushed as seen through it (the game's own camera-relative control, given
 * this camera's heading).  It collides with the rooms and furniture as they
 * are drawn (reipan_ots_geometry.h), so it looks over a low table and stops at
 * a wall or a closed door.
 *
 * It only replaces the ordinary map camera.  Scripted event cameras, the
 * viewfinder, crawling, ladders, the death and damage shots and the other
 * special cameras run as the game made them, and the camera picks up again
 * where it was when they end.
 *
 * Distances are world units: Y grows downwards and Rei stands about 27
 * tall (measured on screen; the title-camera note's seventeen is short).
 *
 * The first-person view, after MioPan's, is the same camera put at her eyes:
 * it takes and gives up the screen by the same rules, but it also goes through
 * doors with her.  Her body faces where the view looks, so the left stick
 * steps relative to it (PlyrFirstPersonMoveCtrl), and the eye is where the
 * viewfinder's is, so raising and lowering the Camera Obscura keeps the aim.
 */

/* What happens when the game cuts to an event camera while the player can
 * still walk -- a ghost appearing, something to look at, or a walk the game
 * films itself (the dream's graveyard path).  Moments that take control away
 * always play their own shot. */
enum
{
    REIPAN_OTS_SCARE_GUIDED = 0,  /* stay over the shoulder, turn once towards
                                     what the event's shot frames */
    REIPAN_OTS_SCARE_ORIGINAL,    /* the event's own shot */
    REIPAN_OTS_SCARE_OFF,         /* stay over the shoulder, look nowhere */
    REIPAN_OTS_SCARE_COUNT
};

typedef struct ReiPan_OverShoulderSettings
{
    int   enabled;          /* 0: the game's fixed cameras */
    int   first_person;     /* with enabled: from her eyes, not her shoulder */
    int   side_left;        /* over the left shoulder instead of the right */
    int   collision;        /* pull in against the drawn scenery */
    int   auto_follow;      /* drift back behind the player while she walks */
    int   invert_y;         /* stick up looks down */
    int   scare_camera;     /* REIPAN_OTS_SCARE_* */
    float distance;         /* how far behind the shoulder, 10..45 */
    float height;           /* pivot height above the feet, 10..32 */
    float side;             /* shoulder offset, 0..12 */
    float fov_deg;          /* vertical field of view, 35..80 */
    float first_person_fov; /* the first-person view's, 45..90 */
    float sensitivity;      /* right-stick speed multiplier, 0.25..3 */
    float smoothing;        /* how much the pivot lags the player, 0..0.8 */
    int   quick_turn;       /* back + a new run press turns the camera 180 degrees */
    int   l3_run;           /* 0 off, 1 hold, 2 toggle while moving */
    float turn_speed_deg;   /* player turn limit per disc frame, 1..30, default 9.7 */
    float rest_pitch_deg;   /* initial and recentered pitch, -40..35, default -8 */
    float stick_yaw_speed;  /* independent right-stick multipliers, 0.1..3 */
    float stick_pitch_speed;
    float target_height;    /* vertical offset above the original look target, -10..10 */
} ReiPan_OverShoulderSettings;

void ReiPan_OverShoulderDefaults(ReiPan_OverShoulderSettings *out);
void ReiPan_OverShoulderGetSettings(ReiPan_OverShoulderSettings *out);
/* Clamped to the ranges above. */
void ReiPan_OverShoulderSetSettings(const ReiPan_OverShoulderSettings *in);

int  ReiPan_OverShoulderEnabled(void);
void ReiPan_OverShoulderSetEnabled(int enabled);

/* ---- the camera (ingame/camera/map_camera.c) --------------------------- */

/* Start of CameraMain(): puts back the game's own camera, so its cameras
 * that ease from where they were keep easing from their own shot. */
void ReiPan_OverShoulderBeginFrame(void);

/* Which camera CameraMain() ran this frame.  REIPAN_OTS_CAM_MAP, the ordinary
 * room camera, is a shot this camera replaces, and REIPAN_OTS_CAM_EVENT too
 * while the player can walk, as the Scare camera setting says; the rest are named for
 * the readout and the log. */
enum
{
    REIPAN_OTS_CAM_NONE = 0,    /* CameraMain() did not pick one */
    REIPAN_OTS_CAM_MAP,         /* the room's own camera */
    REIPAN_OTS_CAM_EVENT,       /* a scripted event camera */
    REIPAN_OTS_CAM_PINNED,      /* aimed at a pinned target */
    REIPAN_OTS_CAM_CRAWL,       /* crawling: the low first-person view */
    REIPAN_OTS_CAM_PEEP,        /* a peep-hole / look view */
    REIPAN_OTS_CAM_FINDER,      /* the Camera Obscura */
    REIPAN_OTS_CAM_STANCE,      /* the stance camera */
    REIPAN_OTS_CAM_APPROACH,    /* the damage / death shot */
    REIPAN_OTS_CAM_TATTOO,      /* a tattoo event */
    REIPAN_OTS_CAM_LADDER,      /* a ladder */
    REIPAN_OTS_CAM_COUNT
};
void ReiPan_OverShoulderNoteCamera(int which);

/* Its name, for the readout. */
const char *ReiPan_OverShoulderCameraName(int which);

/* End of CameraMain()'s camera choice: replaces the shot when it may. */
void ReiPan_OverShoulderCameraCtrl(void);

/* End of CameraMain(). */
void ReiPan_OverShoulderEndFrame(void);

/* This camera is on screen (this frame, once CameraMain() has run). */
int ReiPan_OverShoulderActive(void);

/* ---- the player (ingame/plyr) ------------------------------------------ */

/* The player is walking under this camera: the left stick is relative to
 * it, the right stick is the camera's, the tank control is not used. */
int ReiPan_OverShoulderOwnsMovement(void);

/* Called once per ordinary movement update, including during a turn animation.
 * Returns the extra L3 run request for the game's own speed control. */
int ReiPan_OverShoulderMovement(float direction);
float ReiPan_OverShoulderTurnLimit(void);

/* PlyrMoveDirCtrl(): the heading the left stick is relative to.  `stock_yaw`
 * is the game's own (camera towards the player), `stick_held` whether the
 * stick is pushed.  Returns non-zero and sets *yaw when this camera decides
 * it; across a cut to or from another camera the old heading holds until
 * the stick is let go, so a cut never turns the player round. */
int ReiPan_OverShoulderMoveYaw(float stock_yaw, int stick_held, float *yaw);

/* PlyrFinderModeStart(): ordinary callers open where this camera looked.
 * A manual gamepad entry keeps the player's facing and queues a yaw sync until
 * the finder camera has actually taken over. */
int  ReiPan_OverShoulderFinderKeepFacing(void);
void ReiPan_OverShoulderFinderStart(float *facing, float *pitch, int from_gamepad);

/* The camera is inside the player's shoulder, or is her own eyes: leave her
 * model out. */
int ReiPan_OverShoulderHidePlayer(void);

/* The first-person view is on screen and she is in ordinary control, so the
 * left stick steps relative to the view. */
int ReiPan_FirstPersonWalks(void);

/* PlyrFirstPersonMoveCtrl(): the right stick and the mouse turn her and tilt
 * the view.  `stick_held` as in ReiPan_OverShoulderMoveYaw(). */
void ReiPan_FirstPersonLook(int stick_held);

/* CharPlayerModel::UpdateLight(): non-zero while the first-person view is on
 * screen, with where it looks: the torch follows it. */
int ReiPan_FirstPersonView(float *pitch, float *yaw);

/* ---- readout ------------------------------------------------------------ */

typedef struct ReiPan_OverShoulderDebug
{
    int   active;
    int   over_event;       /* on screen in place of an event camera */
    int   guiding;          /* turning towards an event shot's subject */
    int   game_camera;      /* REIPAN_OTS_CAM_*: what CameraMain() ran */
    int   ticks_since;      /* game ticks since CameraMain() last ran */
    float yaw_deg;
    float pitch_deg;
    float boom;             /* how far the camera hangs back now */
    float allowed;          /* how far the scenery lets it */
    float requested;        /* the distance setting */
    int   pieces;           /* scenery pieces known this frame */
    int   pieces_tested;
    int   triangles_tested;
    int   hit;
    float hit_size[3];      /* world bounds of what stopped it */
} ReiPan_OverShoulderDebug;

void ReiPan_OverShoulderGetDebug(ReiPan_OverShoulderDebug *out);

#ifdef __cplusplus
}
#endif

#endif /* REIPAN_OVER_SHOULDER_H */
