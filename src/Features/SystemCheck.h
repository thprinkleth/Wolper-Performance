#pragma once

#include <memory>
#include <string>
#include <vector>

#include "src/Runtime/ProductExtension.h"

// A read-only look at this PC for the Boost page: its hardware, and what in
// Windows or on the PC holds the game back.
namespace SystemCheck {
    enum class Severity {
        // Costs FPS or smoothness on most PCs.
        Problem,
        // Worth a look; the right choice depends on the player.
        Tip,
    };

    // A Windows settings page a finding can open.
    enum class SettingsPage {
        None,
        Power,
        Display,
        Graphics,
        Captures,
        GameMode,
    };

    struct Finding {
        Severity severity = Severity::Tip;
        std::string title;
        // Data such as what the monitor can do; may be empty.
        std::string detail;
        // How to fix it.
        std::string help;
        SettingsPage page = SettingsPage::None;
    };

    struct Report {
        std::string processor;
        // Threads and cores with extra cache.
        std::string processorDetail;
        std::string memory;
        std::string graphics;
        std::string display;
        // From a finished frame to the screen; empty when not measured.
        std::string displayDelay;
        std::vector<Finding> findings;
    };

    // UI thread. The latest report, or null until the first check, which
    // runs on a worker, is done. `again` starts a new check unless one runs.
    std::shared_ptr<const Report> Latest(bool again = false);
    bool Running();
    // Presentation thread. Notes the game's graphics card and times frames
    // on their way to the screen while a check waits for them.
    void OnPresent(const ProductPresentFrame& frame);
    // Opens a Windows settings page.
    void Open(SettingsPage page);
} // namespace SystemCheck
