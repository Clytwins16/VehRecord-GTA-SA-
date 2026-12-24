// VehRecord - AML plugin, GTA SA Android 2.10 (arm64-v8a)
// Tombol REKAM dan PUTAR tampil di tengah atas layar. Ketuk untuk aktif / stop.
#include <mod/amlmod.h>
#include <mod/logger.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdarg>
#include <cmath>
#include <vector>

MYMOD(net.user.vehrecord, VehRecord, 1.0, User)
NEEDGAME(com.rockstargames.gtasa)

static const char* REC_PATH =
    "/sdcard/Android/data/com.rockstargames.gtasa/files/vehrec.bin";

// Catatan ditulis ke file supaya bisa dibaca tanpa logcat
static void Log(const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    logger->Info("%s", buf);
    FILE* f = fopen("/sdcard/Android/data/com.rockstargames.gtasa/files/vehrec_log.txt", "a");
    if (f) { fprintf(f, "%s\n", buf); fclose(f); }
}

// Frame = waktu + right, forward, up, pos
struct Frame { uint32_t t; float m[4][3]; };

enum State { IDLE, RECORDING, PLAYING };
static State state = IDLE;
static std::vector<Frame> frames;
static uint32_t startTime = 0;
static size_t cursor = 0;
static void* recVeh = nullptr;
static volatile bool reqRec = false, reqPlay = false;

// Offset m_vecMoveSpeed, dicari otomatis saat merekam
static int velOff = -1;
static const int SCAN_FROM = 0x30, SCAN_TO = 0x200;
static int hits[(SCAN_TO - SCAN_FROM) / 4];
static int samples = 0;

static void* (*FindPlayerVehicle)(int, bool);
static void (*UpdateRW)(void*);
static void (*UpdateRwFrame)(void*);
static uint32_t* timeMs;
static uint8_t* rsGlobal;

static float* GetMatrix(void* veh) {
    float* m = *(float**)((uint8_t*)veh + 0x18);
    if (!m) return nullptr;
    float len = m[0]*m[0] + m[1]*m[1] + m[2]*m[2];
    return (len > 0.8f && len < 1.2f) ? m : nullptr;  // cek kewarasan
}

struct Vec3 { float x, y, z; };
static int model = 0;            // model mobil yang direkam
static void* ghost = nullptr;    // mobil yang memutar rekaman
static void* driver = nullptr;
static uint32_t nextSmoke = 0, nextFire = 0;
static float lastSpeed = 0;

static void* (*CreateCar)(int, Vec3, uint8_t);
static void (*RequestModel)(int, int);
static void (*LoadModels)(bool);
static void* (*SetUpDriver)(void*, int, bool, bool);
static void (*RemovePed)(void*);
static void (*WorldRemove)(void*);
static void (*RemoveRefs)(void*);
static void* (*CreateFx)(void*, const char*, Vec3*, void*, uint8_t);
static void (*PlayAndKill)(void*);
static void* fxMan;

static void Effect(const char* name, const float* m) {
    if (!CreateFx || !PlayAndKill || !fxMan) return;
    Vec3 p = { m[12] - m[4]*2.4f - m[0]*0.5f,   // belakang mobil, sisi knalpot
               m[13] - m[5]*2.4f - m[1]*0.5f,
               m[14] - m[6]*2.4f - 0.3f };
    void* fx = CreateFx(fxMan, name, &p, nullptr, 1);
    if (fx) PlayAndKill(fx);
}

static void RemoveGhost() {
    if (!ghost) return;
    // Kalau pemain sedang di dalamnya, biarkan jadi mobil biasa
    if (FindPlayerVehicle(-1, false) != ghost) {
        if (driver && RemovePed) RemovePed(driver);
        WorldRemove(ghost);
        RemoveRefs(ghost);
        void** vtable = *(void***)ghost;
        ((void (*)(void*))vtable[1])(ghost);   // deleting destructor
    }
    ghost = driver = nullptr;
}

static bool SpawnGhost() {
    if (model < 400 || model > 611) return false;
    RequestModel(model, 2);
    LoadModels(false);
    const Frame& f = frames.front();
    ghost = CreateCar(model, {f.m[3][0], f.m[3][1], f.m[3][2]}, 0);
    if (!ghost) return false;
    if (SetUpDriver) driver = SetUpDriver(ghost, -1, false, false);
    return true;
}

static void Capture(const float* m, uint32_t t) {
    Frame f;
    f.t = t;
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 3; c++) f.m[r][c] = m[r*4 + c];
    frames.push_back(f);
}

static void Calibrate(void* veh) {
    if (velOff >= 0 || frames.size() < 2) return;
    const Frame& a = frames[frames.size() - 2];
    const Frame& b = frames.back();
    float steps = (b.t - a.t) * 0.05f;  // satuan speed game: per 1/50 detik
    if (steps <= 0.0f) return;
    float e[3], len = 0;
    for (int c = 0; c < 3; c++) {
        e[c] = (b.m[3][c] - a.m[3][c]) / steps;
        len += e[c]*e[c];
    }
    len = sqrtf(len);
    if (len < 0.15f) return;  // mobil harus cukup kencang
    samples++;
    for (int off = SCAN_FROM, i = 0; off < SCAN_TO; off += 4, i++) {
        const float* v = (const float*)((uint8_t*)veh + off);
        float err = 0;
        for (int c = 0; c < 3; c++) err += (v[c]-e[c]) * (v[c]-e[c]);
        if (sqrtf(err) < len * 0.2f) hits[i]++;
        if (samples >= 40 && hits[i] > samples * 8 / 10) {
            velOff = off;
            Log("Offset velocity ketemu: 0x%X", off);
            return;
        }
    }
}

static void Save() {
    FILE* f = fopen(REC_PATH, "wb");
    if (!f) { Log("Gagal menulis %s", REC_PATH); return; }
    uint32_t n = frames.size();
    fwrite("VR02", 4, 1, f);
    fwrite(&model, 4, 1, f);
    fwrite(&velOff, 4, 1, f);
    fwrite(&n, 4, 1, f);
    fwrite(frames.data(), sizeof(Frame), n, f);
    fclose(f);
    Log("Tersimpan %u frame", n);
}

static void Load() {
    FILE* f = fopen(REC_PATH, "rb");
    if (!f) return;
    char id[4]; int mdl, off; uint32_t n;
    if (fread(id, 4, 1, f) == 1 && !memcmp(id, "VR02", 4) &&
        fread(&mdl, 4, 1, f) == 1 && fread(&off, 4, 1, f) == 1 &&
        fread(&n, 4, 1, f) == 1 && n < 200000) {
        frames.resize(n);
        if (fread(frames.data(), sizeof(Frame), n, f) == n) { model = mdl; velOff = off; }
        else frames.clear();
    }
    fclose(f);
}

static void Stop() {
    if (state == RECORDING) Save();
    if (state == PLAYING) RemoveGhost();
    state = IDLE;
    Log("Stop");
}

static void Play(void* veh, float* m, uint32_t now) {
    uint32_t t = now - startTime;
    while (cursor + 1 < frames.size() && frames[cursor + 1].t <= t) cursor++;
    if (cursor + 1 >= frames.size()) { Stop(); return; }

    const Frame& a = frames[cursor];
    const Frame& b = frames[cursor + 1];
    float span = (float)(b.t - a.t);
    float k = span > 0 ? (t - a.t) / span : 0;
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 3; c++)
            m[r*4 + c] = a.m[r][c] + (b.m[r][c] - a.m[r][c]) * k;

    if (velOff >= 0 && span > 0) {
        float* vel = (float*)((uint8_t*)veh + velOff);
        for (int c = 0; c < 3; c++) {
            vel[c] = (b.m[3][c] - a.m[3][c]) / (span * 0.05f);
            vel[c + 3] = 0;  // turn speed
        }
    }
    UpdateRW(veh);
    UpdateRwFrame(veh);

    // Asap knalpot + backfire saat mobil melambat mendadak
    float dx = b.m[3][0] - a.m[3][0], dy = b.m[3][1] - a.m[3][1], dz = b.m[3][2] - a.m[3][2];
    float speed = span > 0 ? sqrtf(dx*dx + dy*dy + dz*dz) * 1000.0f / span : lastSpeed;
    if (now >= nextSmoke) { Effect("gunsmoke", m); nextSmoke = now + 150; }
    if (lastSpeed > 12.0f && speed < lastSpeed - 0.25f && now >= nextFire) {
        Effect("gunflash", m);
        nextFire = now + 250 + now % 500;
    }
    lastSpeed = speed;
}

static void Update() {
    void* veh = FindPlayerVehicle(-1, false);
    float* m = veh ? GetMatrix(veh) : nullptr;
    uint32_t now = *timeMs;
    bool wantRec = reqRec, wantPlay = reqPlay;
    reqRec = reqPlay = false;

    if (state == RECORDING && (!m || veh != recVeh)) Stop();

    if (wantRec || wantPlay) {
        Log("Tombol ditekan");
        if (state != IDLE) { Stop(); return; }
        startTime = now;
        cursor = 0;
        if (wantRec) {
            if (!m) return;
            model = *(int16_t*)((uint8_t*)veh + 0x2E);  // m_nModelIndex
            if (model < 400 || model > 611) {
                Log("ID model tidak wajar: %d", model);
                return;
            }
            recVeh = veh;
            frames.clear();
            samples = 0;
            for (int& h : hits) h = 0;
            state = RECORDING;
            Log("Rekam model %d", model);
        } else {
            if (frames.empty()) Load();
            if (!CreateCar || frames.size() < 2 || velOff < 0 || !SpawnGhost()) {
                Log("Tidak bisa memutar rekaman");
                return;
            }
            lastSpeed = 0;
            nextSmoke = nextFire = now;
            state = PLAYING;
            Log("Putar");
        }
    }

    if (state == RECORDING) {
        Capture(m, now - startTime);
        Calibrate(veh);
        if (frames.size() >= 60000) Stop();
    } else if (state == PLAYING) {
        float* gm = GetMatrix(ghost);
        if (gm) Play(ghost, gm, now);
    }
}

// ---------- Tombol di layar ----------
struct Rect { float x1, y1, x2, y2; };
struct Color { uint8_t r, g, b, a; };

static void (*DrawRect)(const Rect&, const Color&);
static void (*AsciiToGxt)(const char*, uint16_t*);
static void (*PrintString)(float, float, uint16_t*);
static void (*SetScale)(float);
static void (*SetColor)(Color);
static void (*SetFontStyle)(uint8_t);
static void (*SetOrientation)(uint8_t);

// i = 0 tombol REKAM, i = 1 tombol PUTAR
static Rect Button(int i) {
    float w = *(int*)(rsGlobal + 8), h = *(int*)(rsGlobal + 12);
    float x = w * (i == 0 ? 0.37f : 0.51f);
    return { x, h * 0.02f, x + w * 0.12f, h * 0.11f };
}

static void DrawButton(int i, bool active, const char* label, Color on) {
    Rect r = Button(i);
    Color bg = active ? on : Color{0, 0, 0, 160};
    DrawRect(r, bg);
    if (!AsciiToGxt || !PrintString || !SetScale || !SetColor || !SetFontStyle || !SetOrientation) return;

    uint16_t text[32];
    AsciiToGxt(label, text);
    float h = *(int*)(rsGlobal + 12);
    SetFontStyle(1);
    SetOrientation(0);  // rata tengah
    SetScale(h / 720.0f);
    SetColor({255, 255, 255, 255});
    PrintString((r.x1 + r.x2) * 0.5f, r.y1 + (r.y2 - r.y1) * 0.25f, text);
}

DECL_HOOKv(HudDraw)
{
    HudDraw();
    static bool once = false;
    if (!once) {
        once = true;
        Log("HUD jalan, layar %d x %d", *(int*)(rsGlobal + 8), *(int*)(rsGlobal + 12));
    }
    bool rec = state == RECORDING, play = state == PLAYING;
    DrawButton(0, rec, rec ? "STOP" : "REKAM", {200, 30, 30, 220});
    DrawButton(1, play, play ? "STOP" : "PUTAR", {30, 150, 60, 220});
}

DECL_HOOKv(GameProcess)
{
    GameProcess();
    Update();
}

static int heldFinger = -1;  // jari yang sedang menekan tombol

DECL_HOOKv(TouchEvent, int type, int finger, int x, int y)
{
    // type: 1 = angkat, 2 = sentuh, 3 = geser
    if (type == 2) {
        for (int i = 0; i < 2; i++) {
            Rect r = Button(i);
            if (x >= r.x1 && x <= r.x2 && y >= r.y1 && y <= r.y2) {
                if (i == 0) reqRec = true; else reqPlay = true;
                heldFinger = finger;
                return;  // jangan diteruskan ke game
            }
        }
    } else if (finger == heldFinger) {
        if (type == 1) heldFinger = -1;
        return;
    }
    TouchEvent(type, finger, x, y);
}

ON_MOD_LOAD()
{
    Log("=== VehRecord dimuat ===");
    logger->SetTag("VehRecord");
    uintptr_t base = aml->GetLib("libGTASA.so");
    void* lib = aml->GetLibHandle("libGTASA.so");
    if (!base || !lib) { Log("libGTASA.so tidak ketemu"); return; }

    uintptr_t find  = aml->GetSym(lib, "_Z17FindPlayerVehicleib");
    uintptr_t urw   = aml->GetSym(lib, "_ZN7CEntity8UpdateRWEv");
    uintptr_t urwf  = aml->GetSym(lib, "_ZN7CEntity13UpdateRwFrameEv");
    uintptr_t time  = aml->GetSym(lib, "_ZN6CTimer22m_snTimeInMillisecondsE");
    uintptr_t rs    = aml->GetSym(lib, "RsGlobal");
    uintptr_t proc  = aml->GetSym(lib, "_ZN5CGame7ProcessEv");
    uintptr_t touch = aml->GetSym(lib, "_Z14AND_TouchEventiiii");

    if (!find || !urw || !urwf || !time || !rs || !proc || !touch) {
        Log("Simbol tidak lengkap: %d %d %d %d %d %d %d",
                      !!find, !!urw, !!urwf, !!time, !!rs, !!proc, !!touch);
        return;
    }
    // Fungsi untuk menggambar tombol
    static const char* names[] = {
        "_ZN9CSprite2d8DrawRectERK5CRectRK5CRGBA",
        "_Z14AsciiToGxtCharPKcPt",
        "_ZN5CFont11PrintStringEffPt",
        "_ZN5CFont8SetScaleEf",
        "_ZN5CFont8SetColorE5CRGBA",
        "_ZN5CFont12SetFontStyleEh",
        "_ZN5CFont14SetOrientationEh",
        "_ZN4CHud4DrawEv",
    };
    uintptr_t ui[8];
    for (int i = 0; i < 8; i++) {
        ui[i] = aml->GetSym(lib, names[i]);
        if (!ui[i]) {
            Log("Simbol tidak ada: %s", names[i]);
            if (i == 0 || i == 7) return;  // tanpa ini tombol tidak bisa digambar
        }
    }
    DrawRect       = (void (*)(const Rect&, const Color&))ui[0];
    AsciiToGxt     = (void (*)(const char*, uint16_t*))ui[1];
    PrintString    = (void (*)(float, float, uint16_t*))ui[2];
    SetScale       = (void (*)(float))ui[3];
    SetColor       = (void (*)(Color))ui[4];
    SetFontStyle   = (void (*)(uint8_t))ui[5];
    SetOrientation = (void (*)(uint8_t))ui[6];

    #define SYM(var, name) *(uintptr_t*)&var = aml->GetSym(lib, name)
    SYM(CreateCar,    "_ZN8CCarCtrl18CreateCarForScriptEi7CVectorh");
    SYM(RequestModel, "_ZN10CStreaming12RequestModelEii");
    SYM(LoadModels,   "_ZN10CStreaming22LoadAllRequestedModelsEb");
    SYM(WorldRemove,  "_ZN6CWorld6RemoveEP7CEntity");
    SYM(RemoveRefs,   "_ZN6CWorld32RemoveReferencesToDeletedObjectEP7CEntity");
    // Opsional: kalau tidak ada, fiturnya saja yang dilewati
    SYM(SetUpDriver,  "_ZN8CVehicle11SetUpDriverEibb");
    SYM(RemovePed,    "_ZN11CPopulation9RemovePedEP4CPed");
    SYM(CreateFx,     "_ZN11FxManager_c14CreateFxSystemEPcP5RwV3dP11RwMatrixTagh");
    SYM(PlayAndKill,  "_ZN10FxSystem_c11PlayAndKillEv");
    fxMan = (void*)aml->GetSym(lib, "g_fxMan");
    if (!CreateCar || !RequestModel || !LoadModels || !WorldRemove || !RemoveRefs) {
        Log("Simbol spawn tidak lengkap, PUTAR dimatikan");
        CreateCar = nullptr;
    }
    Log("supir=%d hapusPed=%d efek=%d", !!SetUpDriver, !!RemovePed,
                 CreateFx && PlayAndKill && fxMan);
    // Tanpa RemovePed, jangan buat supir supaya tidak ada ped tertinggal
    if (!RemovePed) SetUpDriver = nullptr;

    FindPlayerVehicle = (void* (*)(int, bool))find;
    UpdateRW = (void (*)(void*))urw;
    UpdateRwFrame = (void (*)(void*))urwf;
    timeMs = (uint32_t*)time;
    rsGlobal = (uint8_t*)rs;

    aml->Hook((void*)proc, (void*)HookOf_GameProcess, (void**)&GameProcess);
    aml->Hook((void*)touch, (void*)HookOf_TouchEvent, (void**)&TouchEvent);
    aml->Hook((void*)ui[7], (void*)HookOf_HudDraw, (void**)&HudDraw);
    Log("VehRecord siap");
}
