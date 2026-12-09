#include "stdafx.h"
#include <iostream>
#include <fstream>
#include <string>
#include <map>
#include <memory>
#include <vector>
#include <algorithm>
#include <sstream>
#include <filesystem>
#include "namespaces.h"
#include "helper.h"
#include "VoiceChat/PeerPreferences.h"

namespace kv {
    ini::Config* userSettings;
    // Owns what userSettings points to.
    static std::unique_ptr<ini::Config> current;

    void ReadAll() {

        try {
            const std::string folder = helper::GetSettingsFolderPath(globals::appName);
            // Without it the path below would name a file in the root of the drive.
            if (folder.empty()) throw std::runtime_error("the local application data folder is not available");
            auto settingsPath = folder + "\\user_settings.ini";
            if (!std::filesystem::exists(settingsPath)) {
                std::ofstream newFile(settingsPath);
            }
            // The file is read again every time the overlay is rebuilt. The
            // copy in use is replaced only by one that could be read, so that
            // a failure then does not cost the menu its values.
            auto loaded = std::make_unique<ini::Config>(settingsPath);
            try {
                loaded->Read();
            }
            catch (...) {
                // With no earlier copy the empty one is kept, for the menu to
                // have somewhere to save to.
                if (!current) {
                    current = std::move(loaded);
                    userSettings = current.get();
                }
                throw;
            }
            current = std::move(loaded);
            userSettings = current.get();
            VoiceChat::peerPreferences.Configure(settingsPath);
        }
        catch (const std::runtime_error& e) {
            throw std::runtime_error(std::format("userSettings->Read: {}", e.what()));
        }
        console::AddLog("successfully read user_settings " + std::to_string(userSettings->Size()) + " entries from " + userSettings->GetPath());

    }
};
