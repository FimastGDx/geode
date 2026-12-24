#pragma once

#include <string_view>

namespace geode::impl {
    /// Mods that the JustLand build refuses to disable or uninstall.
    bool isMandatoryMod(std::string_view id);

    /// Version code baked into this build (GEODE_CUSTOM_VERSION_CODE, set in CMake).
    int getCustomVersionCode();
}
