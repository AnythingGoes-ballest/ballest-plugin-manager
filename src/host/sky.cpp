#include "sky.hpp"

#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <string>

#include "editor.hpp"
#include "engine.hpp"
#include "game.hpp"
#include "log.hpp"
#include "models.hpp"
#include "race.hpp"

using eng::Obj;

namespace sky {
namespace {

struct Vec3 {
    double x = 0, y = 0, z = 0;
};
struct Rot {
    double pitch = 0, yaw = 0, roll = 0;
};

struct State {
    bool active = false;
    std::wstring image, mesh, material;
    double exposure = 1, tintR = 1, tintG = 1, tintB = 1;
    double radius = 15000;
    double yaw = 0;
    bool dirty = false;
};

std::map<int, State> gStates;
int gActiveOwner = -2;
eng::Weak gHolder;
std::shared_ptr<models::Model> gModel;
std::shared_ptr<models::Built> gBuilt;
int gBuildGeneration = -1;
eng::Weak gNativeSky;
bool gNativeHidden = false;
bool gNativeWasHidden = false;
bool gFindNativeTried = false;
double gNextNativeSearch = 0;

void DestroyDome() {
    if (gBuilt) models::Destroy(*gBuilt);
    if (Obj a = eng::Get(gHolder)) eng::Call(a, "K2_DestroyActor");
    gBuilt.reset();
    gModel.reset();
    gHolder = {};
    gBuildGeneration = -1;
}

void RestoreNativeSky() {
    if (gNativeHidden) {
        if (Obj a = eng::Get(gNativeSky)) eng::Call(a, "SetActorHiddenInGame", gNativeWasHidden ? uint8_t{1} : uint8_t{0});
    }
    gNativeSky = {};
    gNativeHidden = false;
    gNativeWasHidden = false;
    gFindNativeTried = false;
}

Obj FindNativeSky() {
    static Obj cls = nullptr;
    if (!cls) cls = eng::FindClass("BP_Sky_Sphere_Stylized_C");
    Obj found = nullptr;
    if (!cls) return nullptr;
    eng::ForEachObject([&](Obj o) {
        if (eng::IsDefaultObject(o) || !eng::IsLive(o) || eng::ClassOf(o) != cls) return true;
        found = o;
        return false;
    });
    return found;
}

void EnsureNativeHidden() {
    if (gNativeHidden && eng::Get(gNativeSky)) return;
    const double now = game::Seconds();
    if (gFindNativeTried && now < gNextNativeSearch) return;
    gFindNativeTried = true;
    gNextNativeSearch = now + 0.5;
    Obj a = FindNativeSky();
    if (!a) return;
    bool hidden = false;
    gNativeWasHidden = eng::ReadBool(a, "bHidden", &hidden) && hidden;
    eng::Call(a, "SetActorHiddenInGame", uint8_t{1});
    gNativeSky = eng::MakeWeak(a);
    gNativeHidden = true;
}

bool CameraLocation(Vec3* out) {
    Obj controller = game::PlayerController();
    Obj manager = controller ? eng::ReadObj(controller, "PlayerCameraManager") : nullptr;
    if (!manager) return false;
    const Vec3 v = eng::Call(manager, "GetCameraLocation").ReturnAs<Vec3>();
    if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) return false;
    *out = v;
    return true;
}

std::string Num(double v) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.6g", v);
    return buf;
}

bool BuildDome(State& st) {
    const std::string material = eng::Narrow(st.material.c_str(), static_cast<int>(st.material.size()));
    const std::string image = eng::Narrow(st.image.c_str(), static_cast<int>(st.image.size()));
    const std::string mesh = eng::Narrow(st.mesh.c_str(), static_cast<int>(st.mesh.size()));
    const double size = st.radius * 2.0;
    std::string text;
    text += "material sky asset " + material + "\n";
    text += "set sky \"Panorama\" \"" + image + "\"\n";
    text += "set sky \"Exposure\" " + Num(st.exposure) + "\n";
    text += "set sky \"Tint\" " + Num(st.tintR) + "," + Num(st.tintG) + "," + Num(st.tintB) + "\n";
    text += "mesh \"" + mesh + "\" size=" + Num(size) + " at=0,0,-" + Num(st.radius) + " material=sky\n";

    auto model = std::make_shared<models::Model>();
    std::string error;
    if (!models::Parse(text, model.get(), &error)) {
        hostlog::Warn("sky: the dome model is not valid (" + error + ")");
        return false;
    }
    Obj holder = models::SpawnHolder();
    Obj root = holder ? eng::ReadObj(holder, "DynamicMeshComponent") : nullptr;
    if (!root) {
        if (holder) eng::Call(holder, "K2_DestroyActor");
        hostlog::Warn("sky: the dome actor could not be made");
        return false;
    }
    eng::Call(root, "SetCollisionEnabled", uint8_t{0});
    eng::Call(root, "SetCastShadow", uint8_t{0});
    eng::Call(root, "SetReceivesDecals", uint8_t{0});
    auto built = std::make_shared<models::Built>(models::Build(*model, root));
    gModel = model;
    gBuilt = built;
    gHolder = eng::MakeWeak(holder);
    gBuildGeneration = game::Generation();
    hostlog::Info("sky: dome built (" + std::to_string(static_cast<int>(st.radius)) + " cm radius, " + image + ")");
    return true;
}

State* Active() {
    auto it = gStates.find(gActiveOwner);
    if (it == gStates.end() || !it->second.active) return nullptr;
    return &it->second;
}

void DropActive() {
    gActiveOwner = -2;
    for (auto& [owner, st] : gStates)
        if (st.active) gActiveOwner = owner;
    if (gActiveOwner == -2) {
        DestroyDome();
        RestoreNativeSky();
    }
}

}  // namespace

void Frame() {
    State* st = Active();
    if (!st || !game::PlayerController() || !race::OnTrack() || editor::Open()) {
        if (!st || !race::OnTrack()) {
            if (eng::Get(gHolder)) DestroyDome();
            else {
                gBuilt.reset();
                gModel.reset();
                gHolder = {};
                gBuildGeneration = -1;
            }
            RestoreNativeSky();
        }
        return;
    }
    if (gBuildGeneration != game::Generation()) {
        // The old map and its dome are gone; rebuild in the new world.
        gBuilt.reset();
        gModel.reset();
        gHolder = {};
        gBuildGeneration = -1;
        gNativeSky = {};
        gNativeHidden = false;
        gNativeWasHidden = false;
        gFindNativeTried = false;
    }
    EnsureNativeHidden();
    if (!eng::Get(gHolder) || gBuildGeneration != game::Generation() || st->dirty) {
        DestroyDome();
        if (!BuildDome(*st)) return;
        st->dirty = false;
    }
    Vec3 cam;
    if (!CameraLocation(&cam)) return;
    Obj holder = eng::Get(gHolder);
    if (!holder) return;
    {
        eng::Params p(eng::FunctionOn(holder, "K2_SetActorLocation"));
        p.Set("NewLocation", cam);
        p.Set("bSweep", uint8_t{0});
        p.Set("bTeleport", uint8_t{1});
        eng::Invoke(holder, p);
    }
    {
        eng::Params p(eng::FunctionOn(holder, "K2_SetActorRotation"));
        p.Set("NewRotation", Rot{0, st->yaw, 0});
        p.Set("bTeleportPhysics", uint8_t{1});
        eng::Invoke(holder, p);
    }
}

void RemoveOwner(int owner) { Clear(owner); }

bool SetPanorama(int owner, const std::wstring& image, const std::wstring& mesh, const std::wstring& material) {
    State& st = gStates[owner];
    st.active = true;
    st.image = image;
    st.mesh = mesh;
    st.material = material;
    st.dirty = true;
    gActiveOwner = owner;
    hostlog::Info("sky: panorama set by plugin " + std::to_string(owner) + " (" +
                  eng::Narrow(image.c_str(), static_cast<int>(image.size())) + ")");
    return true;
}

bool SetExposure(int owner, double exposure) {
    if (!std::isfinite(exposure) || exposure < 0 || exposure > 50) return false;
    auto it = gStates.find(owner);
    if (it == gStates.end()) return false;
    it->second.exposure = exposure;
    it->second.dirty = true;
    return true;
}

bool SetTint(int owner, double r, double g, double b) {
    if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) return false;
    auto it = gStates.find(owner);
    if (it == gStates.end()) return false;
    it->second.tintR = r;
    it->second.tintG = g;
    it->second.tintB = b;
    it->second.dirty = true;
    return true;
}

bool SetRadius(int owner, double radius) {
    if (!std::isfinite(radius) || radius < 100 || radius > 5000000) return false;
    auto it = gStates.find(owner);
    if (it == gStates.end()) return false;
    it->second.radius = radius;
    it->second.dirty = true;
    return true;
}

bool SetYaw(int owner, double degrees) {
    if (!std::isfinite(degrees)) return false;
    auto it = gStates.find(owner);
    if (it == gStates.end()) return false;
    it->second.yaw = std::fmod(degrees, 360.0);
    return true;
}

void Clear(int owner) {
    auto it = gStates.find(owner);
    if (it == gStates.end()) return;
    const bool wasActive = gActiveOwner == owner;
    gStates.erase(it);
    if (wasActive) DropActive();
    hostlog::Info("sky: cleared by plugin " + std::to_string(owner));
}

}  // namespace sky
