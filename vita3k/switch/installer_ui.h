// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <memory>
#include <string>

// What the installer (switch_installer.cpp) shows while it works.
class InstallerUI {
public:
    enum class Work {
        Scan,
        Unpack,
        CleanUp,
        // These begin the next one of the files that count() announced.
        Firmware,
        License,
        Package,
        Archive,
        Folder,
        // These go on with the same one.
        Decrypt,
        Copy,
        Install,
        Update,
    };
    enum class Mark {
        Done,
        Skipped,
        Failed,
        Info,
    };

    virtual ~InstallerUI() = default;
    virtual void count(std::size_t files) = 0;
    virtual void step(Work work, const std::string &name = {}) = 0;
    virtual void progress(int percent) = 0;
    // What became of `name`, or of the current step without one. It's also logged.
    virtual void note(Mark mark, const std::string &text = {}, const std::string &name = {}) = 0;
    // Only the user's own answer is a yes: after a minute, it's a no.
    virtual bool confirm(const std::string &title, const std::string &text, const std::string &yes, const std::string &no) = 0;
    // The end. Goes on by itself only if there's nothing that has to be read.
    virtual void done(Mark mark, const std::string &title, const std::string &text = {}) = 0;
    // The console closes the program.
    virtual bool closing() = 0;
};

std::unique_ptr<InstallerUI> make_installer_ui();
