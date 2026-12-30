#include "sky.hpp"

#include <cmath>
#include <cstdio>
#include <map>
#include <memory>

#include "assets.hpp"
#include "cosmetics.hpp"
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

constexpr double kBuiltRadius = 15000;      // cm: the dome is built at this size, and scaled to the plugin's radius

struct State {
    std::shared_ptr<models::Model> model;   // the dome, read once by SetPanorama
    std::string image;
    std::wstring material;
    double exposure = 1, tint[3] = {1, 1, 1}, radius = kBuiltRadius, yaw = 0;
    long long order = 0;                    // the last one to call SetPanorama shows
};
std::map<int, State> gStates;               // by plugin
long long gOrder = 0;

// The dome in the world, and whose it is.
eng::Weak gHolder;
models::Built gBuilt;
long long gShownOrder = -1;                 // the State::order it was built (or failed to build) for: tried once a map
int gShownGeneration = -1;
bool gLookChanged = false;
eng::Weak gNativeSky;                       // the map's own sky while hidden

State* Active() {
    State* found = nullptr;
    for (auto& [owner, state] : gStates)
        if (!found || state.order > found->order) found = &state;
    return found;
}

// The dome removed and the map's own sky back. (After a map change both are gone already.)
void Remove() {
    if (gShownOrder < 0) return;
    if (Obj holder = eng::Get(gHolder)) {
        models::Destroy(gBuilt);
        eng::Call(holder, "K2_DestroyActor");
    }
    if (Obj own = eng::Get(gNativeSky)) eng::Call(own, "SetActorHiddenInGame", uint8_t{0});
    gHolder = gNativeSky = {};
    gBuilt = {};
    gShownOrder = -1;
}

void HideNativeSky() {
    Obj cls = eng::FindClass("BP_Sky_Sphere_Stylized_C");
    Obj found = nullptr;
    if (cls)
        eng::ForEachObject([&](Obj o) {
            if (eng::ClassOf(o) == cls && !eng::IsDefaultObject(o) && eng::IsLive(o)) found = o;
            return found == nullptr;
        });
    bool hidden = false;
    if (!found || (eng::ReadBool(found, "bHidden", &hidden) && hidden)) return;
    eng::Call(found, "SetActorHiddenInGame", uint8_t{1});
    gNativeSky = eng::MakeWeak(found);
}

void ApplyLook(const State& state) {
    const float tint[4] = {static_cast<float>(state.tint[0]), static_cast<float>(state.tint[1]), static_cast<float>(state.tint[2]), 1};
    models::SetScalar(gBuilt, "Exposure", static_cast<float>(state.exposure));
    models::SetVector(gBuilt, "Tint", tint);
    const double scale = state.radius / kBuiltRadius;
    if (Obj holder = eng::Get(gHolder)) eng::Call(holder, "SetActorScale3D", Vec3{scale, scale, scale});
    gLookChanged = false;
}

bool Build(const State& state) {
    // Checked first: without its material the dome would be a grey ball round the camera.
    Obj material = cosmetics::LoadAsset(assets::ResolveModPath(state.material));
    if (!material || !eng::IsA(material, eng::FindClass("MaterialInterface"))) {
        hostlog::Warn("sky: the material " + eng::Narrow(state.material.c_str(), static_cast<int>(state.material.size())) +
                      " did not load; the map keeps its own sky");
        return false;
    }
    Obj holder = models::SpawnHolder();
    Obj root = holder ? eng::ReadObj(holder, "DynamicMeshComponent") : nullptr;
    if (!root) {
        if (holder) eng::Call(holder, "K2_DestroyActor");
        hostlog::Warn("sky: the dome could not be made");
        return false;
    }
    eng::Call(root, "SetCollisionEnabled", uint8_t{0});
    gBuilt = models::Build(*state.model, root);
    for (Obj part : models::Actors(gBuilt))
        if (Obj mesh = eng::ReadObj(part, "DynamicMeshComponent")) {
            eng::Call(mesh, "SetCollisionEnabled", uint8_t{0});
            eng::Call(mesh, "SetCastShadow", uint8_t{0});
        }
    gHolder = eng::MakeWeak(holder);
    hostlog::Info("sky: dome built (" + state.image + ")");
    return true;
}

}  // namespace

void Frame() {
    if (gStates.empty() && gShownOrder < 0) return;
    State* state = Active();
    if (!state || !game::PlayerController() || !race::OnTrack() || editor::Open()) return Remove();
    if (gShownOrder != state->order || gShownGeneration != game::Generation()) {
        Remove();
        gShownOrder = state->order;
        gShownGeneration = game::Generation();
        if (Build(*state)) {
            HideNativeSky();
            gLookChanged = true;
        }
    }
    Obj holder = eng::Get(gHolder);
    if (!holder) return;
    if (gLookChanged) ApplyLook(*state);
    Obj manager = eng::ReadObj(game::PlayerController(), "PlayerCameraManager");
    if (!manager) return;
    const Vec3 camera = eng::Call(manager, "GetCameraLocation").ReturnAs<Vec3>();
    eng::Params move(eng::FunctionOn(holder, "K2_SetActorLocationAndRotation"));
    move.Set("NewLocation", camera);
    move.Set("NewRotation", Rot{0, state->yaw, 0});
    move.Set("bSweep", uint8_t{0});
    move.Set("bTeleport", uint8_t{1});
    eng::Invoke(holder, move);
}

bool SetPanorama(int owner, const std::wstring& image, const std::wstring& mesh, const std::wstring& material, std::string* error) {
    const auto narrow = [](const std::wstring& s) { return eng::Narrow(s.c_str(), static_cast<int>(s.size())); };
    char size[96];
    std::snprintf(size, sizeof size, "\" size=%.0f at=0,0,-%.0f material=sky\n", kBuiltRadius * 2, kBuiltRadius);
    auto model = std::make_shared<models::Model>();
    if (!models::Parse("material sky asset " + narrow(material) + "\nset sky \"Panorama\" \"" + narrow(image) + "\"\nmesh \"" +
                           narrow(mesh) + size,
                       model.get(), error))
        return false;
    State& state = gStates[owner];              // (a changed picture keeps the exposure, tint, radius and yaw)
    state.model = model;
    state.image = narrow(image);
    state.material = material;
    state.order = ++gOrder;
    return true;
}

namespace {
State* Of(int owner) {
    auto it = gStates.find(owner);
    return it == gStates.end() ? nullptr : &it->second;
}
}  // namespace

bool SetExposure(int owner, double exposure) {
    State* state = Of(owner);
    if (!state || !std::isfinite(exposure) || exposure < 0 || exposure > 50) return false;
    state->exposure = exposure;
    return gLookChanged = true;
}

bool SetTint(int owner, double r, double g, double b) {
    State* state = Of(owner);
    if (!state || !std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) return false;
    state->tint[0] = r;
    state->tint[1] = g;
    state->tint[2] = b;
    return gLookChanged = true;
}

bool SetRadius(int owner, double radius) {
    State* state = Of(owner);
    if (!state || !std::isfinite(radius) || radius < 100 || radius > 5000000) return false;
    state->radius = radius;
    return gLookChanged = true;
}

bool SetYaw(int owner, double degrees) {
    State* state = Of(owner);
    if (!state || !std::isfinite(degrees)) return false;
    state->yaw = std::fmod(degrees, 360.0);
    return true;
}

void Clear(int owner) {
    if (gStates.erase(owner)) Frame();
}

void RemoveOwner(int owner) { Clear(owner); }

}  // namespace sky
