// Crash Cam - slow-motion crash camera for GTA San Andreas (Android, AML + SAUtils)
//
// When the player's vehicle loses a lot of speed in a split second (a hard crash),
// the game slows down and the camera jumps to a random spot beside the car and
// watches it, Burnout-style. After a few seconds everything goes back to normal.
//
// Uses only game script commands through SAUtils, so there are no hard-coded
// memory addresses and it works for both 32-bit and 64-bit builds.
//
// Settings: AML config file (name = net.miu.crashcam, created on first launch).

#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

#include "isautils.h"

MYMODCFG(net.miu.crashcam, Crash Cam, 1.0.0, Miu)
BEGIN_DEPLIST()
    ADD_DEPENDENCY(net.rusjj.gtasa.utils)
END_DEPLIST()

/* ------------------------------------------------------------------ */
/* Script commands (see https://library.sannybuilder.com/#/sa_mobile)   */
/* i = int, f = float, v = variable (read + written back), b = bool     */
/* ------------------------------------------------------------------ */
DEFOPCODE(015D, SET_TIME_SCALE,          f);
DEFOPCODE(015F, SET_FIXED_CAMERA_POS,    ffffff);
DEFOPCODE(0160, POINT_CAMERA_AT_POINT,   fffi);
DEFOPCODE(02EB, RESTORE_CAMERA_JUMPCUT,  );
DEFOPCODE(0373, SET_CAMERA_BEHIND_PLAYER,);
DEFOPCODE(01F5, GET_PLAYER_CHAR,         iv);
DEFOPCODE(0256, IS_PLAYER_PLAYING,       i);
DEFOPCODE(00DF, IS_CHAR_IN_ANY_CAR,      i);
DEFOPCODE(03C0, STORE_CAR_CHAR_IS_IN,    iv);
DEFOPCODE(02E3, GET_CAR_SPEED,           iv);
DEFOPCODE(00AA, GET_CAR_COORDINATES,     ivvv);

/* ------------------------------------------------------------------ */
/* Settings                                                            */
/* ------------------------------------------------------------------ */
struct Settings
{
    bool  enabled;
    bool  useCamera;
    float minSpeed;        // car must be at least this fast before the hit
    float minDrop;         // ...and lose at least this much speed
    int   windowMs;        // ...within about this many milliseconds
    float timeScale;       // game speed while slow-mo (1.0 = normal)
    float slowSeconds;     // real seconds the effect lasts
    float cooldownSeconds; // pause before it can trigger again
    float camDistMin, camDistMax;
    float camHeightMin, camHeightMax;
};
static Settings S;

static float Clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

static float CfgFloat(const char* key, float def)
{
    ConfigEntry* e = cfg->Bind(key, def, "CrashCam");
    float v = e->GetFloat();
    delete e;
    return v;
}
static int CfgInt(const char* key, int def)
{
    ConfigEntry* e = cfg->Bind(key, def, "CrashCam");
    int v = e->GetInt();
    delete e;
    return v;
}

static void LoadSettings()
{
    S.enabled         = CfgInt("Enabled", 1) != 0;
    S.useCamera       = CfgInt("UseCrashCamera", 1) != 0;
    S.minSpeed        = Clampf(CfgFloat("MinSpeedBeforeHit", 10.0f), 1.0f, 100.0f);
    S.minDrop         = Clampf(CfgFloat("MinSpeedLoss", 10.0f), 1.0f, 100.0f);
    S.windowMs        = (int)Clampf((float)CfgInt("DetectWindowMs", 50), 10.0f, 500.0f);
    S.timeScale       = Clampf(CfgFloat("SlowMotionScale", 0.2f), 0.05f, 1.0f);
    S.slowSeconds     = Clampf(CfgFloat("SlowMotionSeconds", 2.8f), 0.3f, 10.0f);
    S.cooldownSeconds = Clampf(CfgFloat("CooldownSeconds", 2.0f), 0.0f, 60.0f);
    S.camDistMin      = Clampf(CfgFloat("CameraDistanceMin", 6.0f), 2.0f, 40.0f);
    S.camDistMax      = Clampf(CfgFloat("CameraDistanceMax", 9.0f), S.camDistMin, 60.0f);
    S.camHeightMin    = Clampf(CfgFloat("CameraHeightMin", 0.5f), -2.0f, 20.0f);
    S.camHeightMax    = Clampf(CfgFloat("CameraHeightMax", 2.5f), S.camHeightMin, 30.0f);
    cfg->Save();
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */
static inline int64_t NowMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static inline float AsFloat(uint32_t raw) { float f; memcpy(&f, &raw, sizeof(f)); return f; }
static inline float Rand01() { return (float)rand() / (float)RAND_MAX; }
static inline float RandRange(float lo, float hi) { return lo + Rand01() * (hi - lo); }

ISAUtils* sautils = nullptr;

// Script variables must live outside the functions (see the note in isautils.h).
static uint32_t v_ped = 0, v_car = 0, v_speed = 0, v_x = 0, v_y = 0, v_z = 0;

enum State { ST_IDLE, ST_SLOWMO, ST_COOLDOWN };
static State    g_state       = ST_IDLE;
static bool     g_havePrev    = false;
static float    g_prevSpeed   = 0.0f;
static int64_t  g_prevMs      = 0;
static int64_t  g_stateStart  = 0;
static uint32_t g_activeCar   = 0;

// Returns true if the local player is alive and inside a vehicle.
static bool GetPlayerCar(uint32_t* outCar)
{
    if(!sautils->ScriptCommand(&scm_IS_PLAYER_PLAYING, 0)) return false;

    v_ped = 0;
    sautils->ScriptCommand(&scm_GET_PLAYER_CHAR, 0, &v_ped);
    if(v_ped == 0) return false;

    if(!sautils->ScriptCommand(&scm_IS_CHAR_IN_ANY_CAR, (int)v_ped)) return false;

    v_car = 0;
    sautils->ScriptCommand(&scm_STORE_CAR_CHAR_IS_IN, (int)v_ped, &v_car);
    if(v_car == 0) return false;

    *outCar = v_car;
    return true;
}

/* ------------------------------------------------------------------ */
/* Effect                                                              */
/* ------------------------------------------------------------------ */
static void StartSlowMo(uint32_t car, int64_t now)
{
    v_x = v_y = v_z = 0;
    sautils->ScriptCommand(&scm_GET_CAR_COORDINATES, (int)car, &v_x, &v_y, &v_z);
    const float cx = AsFloat(v_x), cy = AsFloat(v_y), cz = AsFloat(v_z);

    sautils->ScriptCommand(&scm_SET_TIME_SCALE, S.timeScale);

    if(S.useCamera)
    {
        const float ang  = RandRange(0.0f, 2.0f * (float)M_PI);
        const float dist = RandRange(S.camDistMin, S.camDistMax);
        const float h    = RandRange(S.camHeightMin, S.camHeightMax);
        sautils->ScriptCommand(&scm_SET_FIXED_CAMERA_POS,
                               cx + cosf(ang) * dist, cy + sinf(ang) * dist, cz + h,
                               0.0f, 0.0f, 0.0f);
        sautils->ScriptCommand(&scm_POINT_CAMERA_AT_POINT, cx, cy, cz, 2);
    }

    g_activeCar  = car;
    g_stateStart = now;
    g_state      = ST_SLOWMO;
}

static void EndSlowMo(int64_t now)
{
    sautils->ScriptCommand(&scm_SET_TIME_SCALE, 1.0f);

    if(S.useCamera)
    {
        sautils->ScriptCommand(&scm_RESTORE_CAMERA_JUMPCUT);
        if(sautils->ScriptCommand(&scm_IS_PLAYER_PLAYING, 0))
            sautils->ScriptCommand(&scm_SET_CAMERA_BEHIND_PLAYER);
    }

    g_havePrev   = false;
    g_stateStart = now;
    g_state      = ST_COOLDOWN;
}

static void OnPlayerUpdate(uintptr_t /*playerInfo*/)
{
    if(!S.enabled || !sautils) return;

    const int64_t now = NowMs();

    switch(g_state)
    {
        case ST_IDLE:
        {
            uint32_t car;
            if(!GetPlayerCar(&car)) { g_havePrev = false; return; }

            v_speed = 0;
            sautils->ScriptCommand(&scm_GET_CAR_SPEED, (int)car, &v_speed);
            const float speed = AsFloat(v_speed);

            if(!g_havePrev || now < g_prevMs)
            {
                g_prevSpeed = speed; g_prevMs = now; g_havePrev = true;
                return;
            }
            if(now - g_prevMs < S.windowMs) return;

            const float drop = g_prevSpeed - speed;
            const bool  hit  = (g_prevSpeed >= S.minSpeed) && (drop >= S.minDrop);
            if(hit) logger->Info("Crash detected: speed %.1f -> %.1f", g_prevSpeed, speed);

            g_prevSpeed = speed; g_prevMs = now;
            if(hit) StartSlowMo(car, now);
            break;
        }

        case ST_SLOWMO:
        {
            uint32_t car = 0;
            const bool stillInCar = GetPlayerCar(&car) && car == g_activeCar;
            const bool timeUp = (now < g_stateStart) ||
                                (now - g_stateStart >= (int64_t)(S.slowSeconds * 1000.0f));
            if(!stillInCar || timeUp) { EndSlowMo(now); return; }

            if(S.useCamera)
            {
                v_x = v_y = v_z = 0;
                sautils->ScriptCommand(&scm_GET_CAR_COORDINATES, (int)car, &v_x, &v_y, &v_z);
                sautils->ScriptCommand(&scm_POINT_CAMERA_AT_POINT,
                                       AsFloat(v_x), AsFloat(v_y), AsFloat(v_z), 2);
            }
            break;
        }

        case ST_COOLDOWN:
        {
            if(now < g_stateStart ||
               now - g_stateStart >= (int64_t)(S.cooldownSeconds * 1000.0f))
                g_state = ST_IDLE;
            break;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Entry point                                                         */
/* ------------------------------------------------------------------ */
ON_MOD_LOAD()
{
    logger->SetTag("CrashCam");

    sautils = (ISAUtils*)GetInterface("SAUtils");
    if(!sautils)
    {
        logger->Error("SAUtils was not found. Crash Cam needs SAUtils to work.");
        return;
    }

    LoadSettings();
    srand((unsigned int)NowMs());

    sautils->AddPlayerUpdateListener(OnPlayerUpdate, true);

    logger->Info("Loaded. enabled=%d camera=%d minSpeed=%.1f minLoss=%.1f slow=%.2fx for %.1fs",
                 (int)S.enabled, (int)S.useCamera, S.minSpeed, S.minDrop, S.timeScale, S.slowSeconds);
}
