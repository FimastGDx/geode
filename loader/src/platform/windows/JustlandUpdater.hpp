#pragma once

namespace geode::justland {
    /// Checks the JustLand CDN for loader and mandatory mod updates and installs
    /// them before the loader sets up and loads mods on Windows.
    void checkForUpdates();
}
