#include "Mandatory.hpp"

#include <string_view>

#ifndef GEODE_CUSTOM_VERSION_CODE
#define GEODE_CUSTOM_VERSION_CODE 0
#endif

namespace {
    // keep in sync with the internal mods bundled by the launcher (app/src/main/assets/mods)
    constexpr std::string_view MANDATORY_MOD_IDS[] = {
        "geode.node-ids",
        "fimastgd.justland",
    };
}

bool geode::impl::isMandatoryMod(std::string_view id) {
    for (auto mandatory : MANDATORY_MOD_IDS) {
        if (mandatory == id) {
            return true;
        }
    }
    return false;
}

int geode::impl::getCustomVersionCode() {
    return GEODE_CUSTOM_VERSION_CODE;
}
