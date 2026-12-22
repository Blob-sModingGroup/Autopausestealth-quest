// AutoPauseStealth for Quest 1.40.8 - based on AutoPauseStealth by Aryetis (MIT).
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>

#include "scotland2/shared/loader.hpp"
#include "paper2_scotland2/shared/logger.hpp"
#include "beatsaber-hook/shared/utils/il2cpp-functions.hpp"
#include "beatsaber-hook/shared/utils/hooking.hpp"
#include "custom-types/shared/register.hpp"
#include "bsml/shared/BSML.hpp"
#include "bsml/shared/BSML-Lite.hpp"

#include "GlobalNamespace/AudioTimeSyncController.hpp"
#include "GlobalNamespace/GameSongController.hpp"
#include "GlobalNamespace/MultiplayerController.hpp"
#include "GlobalNamespace/PauseMenuManager.hpp"
#include "GlobalNamespace/ScoreController.hpp"
#include "GlobalNamespace/StandardLevelRestartController.hpp"
#include "GlobalNamespace/VRController.hpp"
#include "HMUI/ViewController.hpp"
#include "UnityEngine/Resources.hpp"
#include "UnityEngine/Time.hpp"
#include "UnityEngine/Transform.hpp"
#include "UnityEngine/XR/XRNode.hpp"
#include "UnityEngine/SceneManagement/Scene.hpp"
#include "UnityEngine/SceneManagement/SceneManager.hpp"

using namespace UnityEngine;

static modloader::ModInfo modInfo{MOD_ID, VERSION, 0};
static constexpr auto logger = Paper::ConstLoggerContext("AutoPauseStealth");

// ---- config ----
static const char* cfgDir = "/sdcard/ModData/com.beatgames.beatsaber/Configs";
static const char* cfgFile = "/sdcard/ModData/com.beatgames.beatsaber/Configs/AutoPauseStealth.txt";
static bool enabled = true, reloadOnFail = false;
static float fpsThreshold = 70, stabilityDuration = 0.3f, maxWait = 5;

static void SaveCfg() {
    std::error_code ec;
    std::filesystem::create_directories(cfgDir, ec);
    std::ofstream out(cfgFile, std::ios::trunc);
    out << "enabled " << enabled << "\nreloadOnFail " << reloadOnFail << "\nfpsThreshold " << fpsThreshold
        << "\nstabilityDuration " << stabilityDuration << "\nmaxWait " << maxWait << '\n';
}
static void LoadCfg() {
    std::ifstream in(cfgFile);
    if (!in) { SaveCfg(); return; }
    std::string k; float v;
    while (in >> k >> v) {
        if (k == "enabled") enabled = v != 0;
        else if (k == "reloadOnFail") reloadOnFail = v != 0;
        else if (k == "fpsThreshold") fpsThreshold = std::clamp(v, 30.0f, 150.0f);
        else if (k == "stabilityDuration") stabilityDuration = std::clamp(v, 0.1f, 2.0f);
        else if (k == "maxWait") maxWait = std::clamp(v, 1.0f, 10.0f);
    }
}

// ---- state ----
static bool stabilityActive = false;
static float stabilityTimer = 0, elapsed = 0;
static GlobalNamespace::GameSongController* songController = nullptr;
static GlobalNamespace::ScoreController* scoreController = nullptr;

static void Resume() {
    stabilityActive = false;
    if (scoreController && Object::IsNativeObjectAlive(scoreController)) scoreController->set_enabled(true);
    if (songController && Object::IsNativeObjectAlive(songController)) songController->ResumeSong();
}

static void Stop() { stabilityActive = false; }

// the song has just started: pause it right away, without any pause menu
MAKE_HOOK_MATCH(SongStart, &GlobalNamespace::AudioTimeSyncController::StartSong, void, GlobalNamespace::AudioTimeSyncController* self, float offset) {
    SongStart(self, offset);
    stabilityActive = false;
    if (!enabled) return;
    try {
        if (Resources::FindObjectsOfTypeAll<GlobalNamespace::MultiplayerController*>().size() > 0) {
            logger.info("Multiplayer session, not pausing");
            return;
        }
        auto scores = Resources::FindObjectsOfTypeAll<GlobalNamespace::ScoreController*>();
        auto songs = Resources::FindObjectsOfTypeAll<GlobalNamespace::GameSongController*>();
        if (scores.size() == 0 || songs.size() == 0) { logger.warn("Score or song controller not found"); return; }
        scoreController = scores[scores.size() - 1];
        songController = songs[songs.size() - 1];
        scoreController->set_enabled(false);
        songController->PauseSong();
        stabilityActive = true;
        stabilityTimer = 0;
        elapsed = 0;
        logger.info("Paused the start of the song until the framerate is stable");
    } catch (...) {
        logger.error("Could not pause the song start");
        stabilityActive = false;
    }
}

// if the player pauses by hand during the wait, stop interfering
MAKE_HOOK_MATCH(ShowMenu, &GlobalNamespace::PauseMenuManager::ShowMenu, void, GlobalNamespace::PauseMenuManager* self) {
    ShowMenu(self);
    if (stabilityActive) {
        logger.info("Pause requested during the check, turning the check off");
        Stop();
    }
}

MAKE_HOOK_MATCH(ControllerUpdate, &GlobalNamespace::VRController::Update, void, GlobalNamespace::VRController* self) {
    ControllerUpdate(self);
    if (self->get_node().value__ != UnityEngine::XR::XRNode::RightHand.value__) return;
    if (!stabilityActive) return;
    try {
        float dt = Time::get_unscaledDeltaTime();
        if (dt <= 0) return;
        elapsed += dt;
        float fps = 1.0f / dt;
        if (fps > fpsThreshold) {
            stabilityTimer += dt;
            if (stabilityTimer >= stabilityDuration) {
                logger.info("Framerate is stable, resuming the song");
                Resume();
                return;
            }
        } else {
            stabilityTimer = 0;
        }
        if (elapsed >= maxWait) {
            if (reloadOnFail) {
                auto restarts = Resources::FindObjectsOfTypeAll<GlobalNamespace::StandardLevelRestartController*>();
                if (restarts.size() > 0) {
                    logger.info("Framerate never stabilized, restarting the level");
                    stabilityActive = false;
                    restarts[restarts.size() - 1]->RestartLevel();
                    return;
                }
            }
            logger.info("Waited long enough, resuming the song");
            Resume();
        }
    } catch (...) {
        logger.error("AutoPauseStealth failed, resuming the song");
        stabilityActive = false;
    }
}

// ---- settings ----
static void SettingsActivated(HMUI::ViewController* self, bool firstActivation, bool, bool) {
    if (!firstActivation) return;
    auto box = BSML::Lite::CreateScrollableSettingsContainer(self->get_transform());
    Transform* p = box->get_transform().ptr();

    BSML::Lite::CreateText(p, "Set Desired Minimal FPS just below your headset's refresh rate (70 for 72, 85 for 90, 115 for 120)", 3.5f);
    BSML::Lite::CreateToggle(p, "Enabled", enabled, [](bool v) { enabled = v; SaveCfg(); });
    BSML::Lite::CreateSliderSetting(p, "Desired Minimal FPS", 5.0f, fpsThreshold, 55, 150, [](float v) { fpsThreshold = v; SaveCfg(); });
    BSML::Lite::CreateSliderSetting(p, "FPS Stability Check Duration", 0.1f, stabilityDuration, 0.2f, 1, [](float v) { stabilityDuration = v; SaveCfg(); });
    BSML::Lite::CreateSliderSetting(p, "Force Game Start Duration", 1.0f, maxWait, 1, 10, [](float v) { maxWait = v; SaveCfg(); });
    BSML::Lite::CreateToggle(p, "Reload If FPS Stabilization Failed", reloadOnFail, [](bool v) { reloadOnFail = v; SaveCfg(); });
}

extern "C" __attribute__((visibility("default"))) void setup(CModInfo* info) {
    *info = modInfo.to_c();
    Paper::Logger::RegisterFileContextId(MOD_ID);
    LoadCfg();
}

extern "C" __attribute__((visibility("default"))) void late_load() {
    il2cpp_functions::Init();
    custom_types::Register::AutoRegister();
    BSML::Init();
    BSML::Register::RegisterSettingsMenu("AutoPauseStealth", SettingsActivated, false);
    INSTALL_HOOK(logger, SongStart);
    INSTALL_HOOK(logger, ShowMenu);
    INSTALL_HOOK(logger, ControllerUpdate);
    logger.info("AutoPauseStealth ready");
}
