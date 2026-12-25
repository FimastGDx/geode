#include "JustlandUpdater.hpp"

#include <Geode/DefaultInclude.hpp>
#include <Geode/loader/Dirs.hpp>
#include <Geode/loader/Mod.hpp>
#include <Geode/utils/VersionInfo.hpp>
#include <Geode/utils/crypto.hpp>
#include <Geode/utils/file.hpp>
#include <Geode/utils/general.hpp>
#include <Geode/utils/string.hpp>
#include <Geode/utils/web.hpp>
#include <asp/fs/fs.hpp>
#include <matjson.hpp>

#include "loader/Mandatory.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace geode::prelude;

void updateGeode();

namespace {
    constexpr std::string_view GEODE_CDN_BASE = "https://cdn.justland.fun/geode/geode-sdk";
    constexpr std::string_view JUSTLAND_MOD_CDN_BASE = "https://cdn.justland.fun/geode/justlandmod";
    constexpr std::string_view NODE_IDS_LATEST_URL = "https://api.geode-sdk.org/v1/mods/geode.node-ids/versions/latest";

    constexpr std::string_view JUSTLAND_MOD_ID = "fimastgd.justland";
    constexpr std::string_view JUSTLAND_MOD_FILE = "fimastgd.justland.geode";
    constexpr std::string_view JUSTLAND_MOD_VERSION_FILE = ".fimastgd.justland.version";

    constexpr std::string_view NODE_IDS_MOD_ID = "geode.node-ids";
    constexpr std::string_view NODE_IDS_FILE = "geode.node-ids.geode";

    asp::Duration metadataTimeout() {
        return asp::Duration::fromSecs(5);
    }

    asp::Duration downloadTimeout() {
        return asp::Duration::fromSecs(300);
    }

    struct ArchiveModInfo {
        std::string id;
        std::string version;
    };

    struct InspectedMod {
        ByteVector data;
        ArchiveModInfo info;
    };

    std::string lowerAscii(std::string str) {
        for (auto& c : str) {
            if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        return str;
    }

    web::WebResponse request(std::string const& url, asp::Duration timeout) {
        return web::WebRequest()
            .timeout(timeout)
            .followRedirects(true)
            .userAgent("Geode")
            .getSync(url, Mod::get());
    }

    std::optional<std::string> fetchText(std::string const& url, asp::Duration timeout) {
        auto response = request(url, timeout);
        if (!response.ok()) {
            log::warn("JustLand: request to {} failed (HTTP {}: {})",
                url, response.code(), response.errorMessage());
            return std::nullopt;
        }
        auto text = response.string();
        if (!text) {
            log::warn("JustLand: unable to read response from {}: {}", url, text.unwrapErr());
            return std::nullopt;
        }
        return std::move(text).unwrap();
    }

    std::optional<ByteVector> fetchBytes(std::string const& url, asp::Duration timeout) {
        auto response = request(url, timeout);
        if (!response.ok()) {
            log::warn("JustLand: download from {} failed (HTTP {}: {})",
                url, response.code(), response.errorMessage());
            return std::nullopt;
        }
        auto data = std::move(response).data();
        if (data.empty()) {
            log::warn("JustLand: download from {} returned no data", url);
            return std::nullopt;
        }
        return data;
    }

    std::optional<int> fetchLatestCode(std::string_view base, std::string_view latestFile) {
        auto url = fmt::format("{}/{}", base, latestFile);
        auto text = fetchText(url, metadataTimeout());
        if (!text) {
            return std::nullopt;
        }
        auto trimmed = utils::string::trim(std::move(*text));
        auto parsed = utils::numFromString<int>(trimmed);
        if (!parsed || parsed.unwrap() <= 0) {
            log::warn("JustLand: invalid version code '{}' from {}", trimmed, url);
            return std::nullopt;
        }
        return parsed.unwrap();
    }

    Result<ArchiveModInfo> parseModArchive(ByteSpan data, std::string_view expectedId, bool requireWindowsBinary) {
        auto unzipRes = file::Unzip::create(data);
        if (!unzipRes) {
            return Err("unable to open archive: {}", unzipRes.unwrapErr());
        }
        auto unzip = std::move(unzipRes).unwrap();

        if (!unzip.hasEntry("mod.json")) {
            return Err("archive is missing mod.json");
        }
        auto jsonRes = unzip.extract("mod.json");
        if (!jsonRes) {
            return Err("unable to extract mod.json: {}", jsonRes.unwrapErr());
        }
        auto jsonData = std::move(jsonRes).unwrap();
        auto parsed = matjson::parse(std::string(jsonData.begin(), jsonData.end()));
        if (!parsed) {
            return Err("unable to parse mod.json: {}", parsed.unwrapErr());
        }
        auto json = std::move(parsed).unwrap();
        if (!json.isObject()) {
            return Err("mod.json is not an object");
        }
        if (!json.contains("id")) {
            return Err("mod.json is missing id");
        }
        auto idRes = json["id"].asString();
        if (!idRes) {
            return Err("mod.json has an invalid id");
        }
        auto id = std::move(idRes).unwrap();
        if (id != expectedId) {
            return Err("unexpected mod id '{}'", id);
        }

        std::string version;
        if (json.contains("version")) {
            if (auto versionRes = json["version"].asString(); versionRes) {
                version = std::move(versionRes).unwrap();
            }
        }

        if (requireWindowsBinary) {
            auto binaryName = fmt::format("{}.dll", expectedId);
            if (!unzip.hasEntry(binaryName)) {
                return Err("archive is missing {}", binaryName);
            }
        }

        return Ok(ArchiveModInfo{std::move(id), std::move(version)});
    }

    Result<InspectedMod> inspectModFile(asp::fs::Path const& path, std::string_view expectedId) {
        auto dataRes = file::readBinary(path);
        if (!dataRes) {
            return Err("unable to read {}: {}", path.string(), dataRes.unwrapErr());
        }
        auto data = std::move(dataRes).unwrap();
        auto infoRes = parseModArchive(data, expectedId, true);
        if (!infoRes) {
            return Err("invalid archive {}: {}", path.string(), infoRes.unwrapErr());
        }
        return Ok(InspectedMod{std::move(data), std::move(infoRes).unwrap()});
    }

    bool writeFileAtomic(asp::fs::PathView path, ByteSpan data) {
        if (auto res = file::writeBinarySafe(path, data); !res) {
            log::error("JustLand: unable to write {}: {}", path.string(), res.unwrapErr());
            return false;
        }
        return true;
    }

    bool writeTextAtomic(asp::fs::PathView path, std::string_view text) {
        if (auto res = file::writeStringSafe(path, text); !res) {
            log::error("JustLand: unable to write {}: {}", path.string(), res.unwrapErr());
            return false;
        }
        return true;
    }

    std::optional<int> readVersionCode(asp::fs::Path const& path) {
        auto text = file::readString(path);
        if (!text) {
            return std::nullopt;
        }
        auto trimmed = utils::string::trim(std::move(text).unwrap());
        auto parsed = utils::numFromString<int>(trimmed);
        if (!parsed || parsed.unwrap() < 0) {
            return std::nullopt;
        }
        return parsed.unwrap();
    }

    bool loaderNeedsRepair() {
        auto gameDir = dirs::getGameDir();
        auto resourcesDir = dirs::getGeodeResourcesDir() / "geode.loader";

        if (!asp::fs::exists(gameDir / "Geode.dll") ||
            !asp::fs::exists(gameDir / "XInput1_4.dll") ||
            !asp::fs::exists(gameDir / "GeodeUpdater.exe")) {
            log::warn("JustLand: loader files are missing");
            return true;
        }
        if (!resourcesDir.exists() ||
            !asp::fs::exists(resourcesDir / "mod.json") ||
            !asp::fs::exists(resourcesDir / "version")) {
            log::warn("JustLand: loader resources are missing or incomplete");
            return true;
        }
        return false;
    }

    bool installLoaderUpdate(int versionCode) {
        auto geodeDir = dirs::getGeodeDir();
        auto justlandDir = geodeDir / "justland";
        auto tempDir = justlandDir / "update-tmp";
        auto updateDir = geodeDir / "update";
        auto url = fmt::format("{}/{}.geode", GEODE_CDN_BASE, versionCode);

        log::info("JustLand: downloading loader {} from {}", versionCode, url);
        auto data = fetchBytes(url, downloadTimeout());
        if (!data) {
            return false;
        }

        auto unzipRes = file::Unzip::create(*data);
        if (!unzipRes) {
            log::error("JustLand: invalid loader archive {}: {}", url, unzipRes.unwrapErr());
            return false;
        }
        auto unzip = std::move(unzipRes).unwrap();
        for (auto required : {
            "Geode.dll",
            "XInput1_4.dll",
            "GeodeUpdater.exe",
            "resources/mod.json",
            "resources/version",
        }) {
            if (!unzip.hasEntry(required)) {
                log::error("JustLand: loader archive {} is missing {}", url, required);
                return false;
            }
        }

        (void) file::createDirectoryAll(justlandDir);
        if (asp::fs::exists(tempDir)) {
            if (auto err = asp::fs::removeDirAll(tempDir, false).err()) {
                log::warn("JustLand: unable to remove old temporary update directory: {}", *err);
            }
        }
        if (auto res = file::createDirectoryAll(tempDir); !res) {
            log::error("JustLand: unable to create temporary update directory: {}", res.unwrapErr());
            return false;
        }

        if (auto res = unzip.extractAllTo(tempDir); !res) {
            log::error("JustLand: unable to extract loader archive: {}", res.unwrapErr());
            (void) asp::fs::removeDirAll(tempDir, false);
            return false;
        }

        if (asp::fs::exists(updateDir)) {
            if (auto err = asp::fs::removeDirAll(updateDir, false).err()) {
                log::error("JustLand: unable to remove old loader update directory: {}", *err);
                (void) asp::fs::removeDirAll(tempDir, false);
                return false;
            }
        }
        if (auto err = asp::fs::move(tempDir, updateDir).err()) {
            log::error("JustLand: unable to move loader update into place: {}", *err);
            return false;
        }

        log::info("JustLand: loader {} installed, restarting", versionCode);
        updateGeode();
        return true;
    }

    void checkLoaderUpdate() {
        bool needsRepair = loaderNeedsRepair();
        auto latest = fetchLatestCode(GEODE_CDN_BASE, "latestVersion.txt");
        int current = geode::impl::getCustomVersionCode();

        if (!latest && !needsRepair) {
            return;
        }

        int target = latest.value_or(current);
        if (needsRepair) {
            target = std::max(target, current);
        }
        if (!needsRepair && target <= current) {
            return;
        }
        if (target <= 0) {
            log::warn("JustLand: no loader version available for repair");
            return;
        }
        if (needsRepair && target <= current) {
            log::info("JustLand: repairing loader with version {}", target);
        }
        else {
            log::info("JustLand: loader update available ({} -> {})", current, target);
        }

        if (!installLoaderUpdate(target)) {
            log::warn("JustLand: loader update failed, keeping the installed loader");
        }
    }

    void checkJustLandModUpdate(asp::fs::Path const& modsDir, asp::fs::Path const& backupDir) {
        auto path = modsDir / JUSTLAND_MOD_FILE;
        auto versionPath = modsDir / JUSTLAND_MOD_VERSION_FILE;
        auto backupPath = backupDir / JUSTLAND_MOD_FILE;
        auto backupVersionPath = backupDir / JUSTLAND_MOD_VERSION_FILE;

        auto installed = inspectModFile(path, JUSTLAND_MOD_ID);
        if (!installed) {
            log::warn("JustLand: {} is missing or invalid: {}", JUSTLAND_MOD_FILE, installed.unwrapErr());
            if (auto backup = inspectModFile(backupPath, JUSTLAND_MOD_ID); backup) {
                auto backupMod = std::move(backup).unwrap();
                if (writeFileAtomic(path, backupMod.data)) {
                    if (auto backupVersion = readVersionCode(backupVersionPath); backupVersion) {
                        (void) writeTextAtomic(versionPath, std::to_string(*backupVersion));
                    }
                    installed = inspectModFile(path, JUSTLAND_MOD_ID);
                    log::info("JustLand: restored {} from the bundled backup", JUSTLAND_MOD_FILE);
                }
            }
        }

        int installedCode = 0;
        if (installed) {
            if (auto version = readVersionCode(versionPath); version) {
                installedCode = *version;
            }
        }

        auto latest = fetchLatestCode(JUSTLAND_MOD_CDN_BASE, "latestVersion.txt");
        if (!latest) {
            log::warn("JustLand: unable to check {} updates", JUSTLAND_MOD_FILE);
            return;
        }
        if (installed && *latest <= installedCode) {
            return;
        }

        auto url = fmt::format("{}/{}.geode", JUSTLAND_MOD_CDN_BASE, *latest);
        log::info("JustLand: downloading {} {} from {}", JUSTLAND_MOD_FILE, *latest, url);
        auto data = fetchBytes(url, downloadTimeout());
        if (!data) {
            return;
        }
        if (auto info = parseModArchive(*data, JUSTLAND_MOD_ID, true); !info) {
            log::error("JustLand: invalid {} archive from {}: {}", JUSTLAND_MOD_FILE, url, info.unwrapErr());
            return;
        }

        if (!writeFileAtomic(path, *data)) {
            return;
        }
        auto versionText = std::to_string(*latest);
        (void) writeTextAtomic(versionPath, versionText);

        if (writeFileAtomic(backupPath, *data)) {
            (void) writeTextAtomic(backupVersionPath, versionText);
        }
        log::info("JustLand: updated {} to version {}", JUSTLAND_MOD_FILE, *latest);
    }

    void checkNodeIdsUpdate(asp::fs::Path const& modsDir, asp::fs::Path const& backupDir) {
        auto path = modsDir / NODE_IDS_FILE;
        auto backupPath = backupDir / NODE_IDS_FILE;

        auto installed = inspectModFile(path, NODE_IDS_MOD_ID);
        if (!installed) {
            log::warn("JustLand: {} is missing or invalid: {}", NODE_IDS_FILE, installed.unwrapErr());
            if (auto backup = inspectModFile(backupPath, NODE_IDS_MOD_ID); backup) {
                auto backupMod = std::move(backup).unwrap();
                if (writeFileAtomic(path, backupMod.data)) {
                    installed = inspectModFile(path, NODE_IDS_MOD_ID);
                    log::info("JustLand: restored {} from the bundled backup", NODE_IDS_FILE);
                }
            }
        }

        std::optional<VersionInfo> installedVersion;
        if (installed) {
            auto parsed = VersionInfo::parse(installed.unwrap().info.version);
            if (parsed) {
                installedVersion = std::move(parsed).unwrap();
            }
            else {
                log::warn("JustLand: unable to parse installed {} version '{}'",
                    NODE_IDS_FILE, installed.unwrap().info.version);
            }
        }

        auto body = fetchText(std::string(NODE_IDS_LATEST_URL), metadataTimeout());
        if (!body) {
            log::warn("JustLand: unable to check {} updates", NODE_IDS_FILE);
            return;
        }
        auto parsedJson = matjson::parse(*body);
        if (!parsedJson) {
            log::warn("JustLand: invalid Node IDs API response: {}", parsedJson.unwrapErr());
            return;
        }
        auto json = std::move(parsedJson).unwrap();
        if (!json.isObject() || !json.contains("payload") || !json["payload"].isObject()) {
            log::warn("JustLand: Node IDs API response is missing payload");
            return;
        }
        auto& payload = json["payload"];
        if (!payload.contains("version") || !payload.contains("download_link")) {
            log::warn("JustLand: Node IDs API response is missing version or download_link");
            return;
        }
        auto versionRes = payload["version"].asString();
        auto linkRes = payload["download_link"].asString();
        if (!versionRes || !linkRes) {
            log::warn("JustLand: Node IDs API response has invalid version or download_link");
            return;
        }
        auto versionString = std::move(versionRes).unwrap();
        auto downloadUrl = std::move(linkRes).unwrap();
        auto latestVersion = VersionInfo::parse(versionString);
        if (!latestVersion) {
            log::warn("JustLand: unable to parse latest Node IDs version '{}': {}",
                versionString, latestVersion.unwrapErr());
            return;
        }
        auto latest = std::move(latestVersion).unwrap();
        if (installedVersion && *installedVersion >= latest) {
            return;
        }

        std::optional<std::string> expectedHash;
        if (payload.contains("hash")) {
            if (auto hashRes = payload["hash"].asString(); hashRes && !hashRes.unwrap().empty()) {
                expectedHash = utils::string::trim(std::move(hashRes).unwrap());
            }
        }

        log::info("JustLand: downloading {} {} from {}", NODE_IDS_FILE, versionString, downloadUrl);
        auto data = fetchBytes(downloadUrl, downloadTimeout());
        if (!data) {
            return;
        }
        if (expectedHash) {
            auto actualHash = lowerAscii(geode::sha256(*data).toString());
            if (actualHash != lowerAscii(*expectedHash)) {
                log::error("JustLand: hash mismatch for {} (expected {}, got {})",
                    NODE_IDS_FILE, *expectedHash, actualHash);
                return;
            }
        }
        if (auto info = parseModArchive(*data, NODE_IDS_MOD_ID, true); !info) {
            log::error("JustLand: invalid {} archive from {}: {}", NODE_IDS_FILE, downloadUrl, info.unwrapErr());
            return;
        }

        if (!writeFileAtomic(path, *data)) {
            return;
        }
        (void) writeFileAtomic(backupPath, *data);
        log::info("JustLand: updated {} to {}", NODE_IDS_FILE, versionString);
    }
}

void geode::justland::checkForUpdates() {
    auto modsDir = dirs::getModsDir();
    auto backupDir = dirs::getGeodeDir() / "justland" / "backup";

    (void) file::createDirectoryAll(modsDir);
    (void) file::createDirectoryAll(backupDir);

    checkLoaderUpdate();
    checkJustLandModUpdate(modsDir, backupDir);
    checkNodeIdsUpdate(modsDir, backupDir);
}
