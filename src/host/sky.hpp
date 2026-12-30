// Custom skyboxes: a plugin's equirectangular panorama (loaded as a runtime texture) on a sky dome around the camera,
// built from a GLB UV sphere and a material from the plugin's cooked assets container. The map's own sky sphere is
// hidden while a sky is active. One sky shows at a time (the last plugin that called SetPanorama); Clear() or
// stopping that plugin restores the map's own sky. Game thread only.
#pragma once
#include <string>

namespace sky {

void Frame();
void RemoveOwner(int owner);

bool SetPanorama(int owner, const std::wstring& image, const std::wstring& mesh, const std::wstring& material, std::string* error);
bool SetExposure(int owner, double exposure);
bool SetTint(int owner, double r, double g, double b);
bool SetRadius(int owner, double radius);       // dome radius around the camera, in cm
bool SetYaw(int owner, double degrees);
void Clear(int owner);

}  // namespace sky
