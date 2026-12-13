// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include "switch_update.h"

#include "switch32_support.h"
#include "switch_download.h"
#include "switch_store.h"
#include "vista_version.h"

#include <util/log.h>

#include <openssl/evp.h>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

namespace fs = std::filesystem;

namespace switch_update {

namespace {

// Vista's releases. Every address is made here from the tag: the answers come
// without a certificate check, so nothing in them is followed as given.
constexpr const char *RELEASE_API = "https://api.github.com/repos/aks796/Vista/releases/latest";
constexpr const char *RELEASE_BASE = "https://github.com/aks796/Vista/releases";
// What each Xenosphere zip puts in package3 (its kernel's and Loader's
// SHA-256), as its download page's own check reads it.
constexpr const char *XENOSPHERE_IDS = "https://raw.githubusercontent.com/aks796/xenosphere/main/tools/package3_ids.json";
constexpr const char *PACKAGE3 = "sdmc:/atmosphere/package3";

// The public halves of the keys that sign Vista's releases (Ed25519), one for
// each person who makes them: an update signed with any of them installs. The
// private half signs a release's vista.nro (switch32/sign_update.sh) and never
// leaves the computer it was made on. A Vista only knows the keys it was built
// with, so a new key's first release is signed with an older one.
constexpr uint8_t UPDATE_KEYS[][32] = {
    // aks796
    { 0xc8, 0xe4, 0xd0, 0x16, 0xca, 0xb9, 0x7b, 0x6a, 0x2a, 0x21, 0xb5, 0x83, 0x02, 0x01, 0x02, 0xbe,
        0x0a, 0x18, 0xbf, 0x48, 0x28, 0x73, 0x20, 0xcb, 0xa7, 0xff, 0xaa, 0xd5, 0x06, 0xca, 0x18, 0x08 },
    // NaGaa95
    { 0x1f, 0xb6, 0x65, 0x50, 0xe6, 0xc5, 0x60, 0xfa, 0x1e, 0x80, 0x0e, 0xde, 0x61, 0x0c, 0x53, 0x5f,
        0x50, 0x56, 0xa3, 0xd5, 0xcb, 0x6d, 0xf0, 0xdf, 0x27, 0xcc, 0xd0, 0x9e, 0xc8, 0x9f, 0x9c, 0x9b },
};

struct Version {
    int part[3] = {};
    int stage = 3; // 0 alpha, 1 beta, 2 release candidate, 3 the release
    int number = 0; // rc2: 2
    int beta = 1; // 0: a beta build of it, which comes before it
    bool ok = false;
};

Version parse_version(std::string tag) {
    Version v;
    if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V'))
        tag.erase(0, 1);
    size_t at = 0;
    for (int i = 0; i < 3; i++) {
        size_t end = at;
        while (end < tag.size() && std::isdigit(static_cast<unsigned char>(tag[end])))
            end++;
        if (end == at) {
            if (i == 0)
                return v;
            break;
        }
        v.part[i] = std::atoi(tag.substr(at, end - at).c_str());
        at = end;
        if (at < tag.size() && tag[at] == '.')
            at++;
        else
            break;
    }
    if (at < tag.size() && tag[at] == '-') {
        std::string pre;
        for (const char c : tag.substr(at + 1))
            pre += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        v.stage = pre.starts_with("rc") ? 2 : pre.starts_with("beta") ? 1 : 0;
        const size_t digit = pre.find_first_of("0123456789");
        v.number = digit == std::string::npos ? 0 : std::atoi(pre.c_str() + digit);
    }
    v.ok = true;
    return v;
}

int compare(const Version &a, const Version &b) {
    const int x[] = { a.part[0], a.part[1], a.part[2], a.stage, a.number, a.beta };
    const int y[] = { b.part[0], b.part[1], b.part[2], b.stage, b.number, b.beta };
    for (size_t i = 0; i < std::size(x); i++)
        if (x[i] != y[i])
            return x[i] < y[i] ? -1 : 1;
    return 0;
}

Version current_version() {
    Version v = parse_version(VISTA_VERSION);
    v.beta = VISTA_BETA ? 0 : 1;
    return v;
}

std::string shown(const Version &v) {
    std::string s = std::to_string(v.part[0]) + "." + std::to_string(v.part[1]);
    if (v.part[2])
        s += "." + std::to_string(v.part[2]);
    const std::string n = v.number ? std::to_string(v.number) : std::string();
    if (v.stage == 2)
        s += " RC" + n;
    else if (v.stage == 1)
        s += " Beta" + (n.empty() ? n : " " + n);
    else if (v.stage == 0)
        s += " Alpha" + (n.empty() ? n : " " + n);
    return s;
}

// A tag as it may go into an address: letters, digits, dots, dashes.
bool plain_tag(const std::string &tag) {
    return !tag.empty() && tag.size() < 40
        && std::all_of(tag.begin(), tag.end(), [](unsigned char c) { return std::isalnum(c) || c == '.' || c == '-' || c == '_'; });
}

std::string text(const YAML::Node &node, const char *key) {
    try {
        const YAML::Node value = node[key];
        return value && value.IsScalar() ? value.as<std::string>() : std::string();
    } catch (const std::exception &) {
        return {};
    }
}

// GitHub's newest release of Vista. False (and why) when it did not answer.
bool fetch_release(Release &out, std::string &why) {
    std::vector<uint8_t> body;
    int status = 0;
    if (!switch_download::https_request(RELEASE_API, { "Accept: application/vnd.github+json", "X-GitHub-Api-Version: 2022-11-28" }, true, body,
            status, {}, why, 2u << 20))
        return false;
    if (status != 200) {
        why = "HTTP " + std::to_string(status);
        return false;
    }
    try {
        const YAML::Node release = YAML::Load(std::string(body.begin(), body.end()));
        Release r;
        r.tag = text(release, "tag_name");
        if (!plain_tag(r.tag) || !parse_version(r.tag).ok) {
            why = "its newest release has no version Vista reads (" + r.tag.substr(0, 40) + ")";
            return false;
        }
        r.name = version_name(r.tag);
        r.notes = release_notes_text(text(release, "body"), 8000);
        r.page = std::string(RELEASE_BASE) + "/tag/" + r.tag;
        r.published = text(release, "published_at").substr(0, 10);
        bool nro = false, sig = false;
        for (const YAML::Node &asset : release["assets"]) {
            const std::string name = text(asset, "name");
            if (name == "vista.nro") {
                nro = true;
                r.size = asset["size"] ? asset["size"].as<uint64_t>(0) : 0;
            } else if (name == "vista.nro.sig") {
                sig = true;
            }
        }
        if (nro)
            r.nro_url = std::string(RELEASE_BASE) + "/download/" + r.tag + "/vista.nro";
        if (sig)
            r.sig_url = std::string(RELEASE_BASE) + "/download/" + r.tag + "/vista.nro.sig";
        out = std::move(r);
        return true;
    } catch (const std::exception &e) {
        why = std::string("its answer was not understood (") + e.what() + ")";
        return false;
    }
}

fs::path saved_path(const std::string &cache_dir) {
    return fs::path(cache_dir) / "software_update.yml";
}

bool load_saved(const std::string &cache_dir, Release &out, int64_t &checked) {
    try {
        const YAML::Node saved = YAML::LoadFile(saved_path(cache_dir).string());
        checked = saved["checked"] ? saved["checked"].as<int64_t>(0) : 0;
        out.tag = text(saved, "tag");
        if (!checked || !plain_tag(out.tag))
            return false;
        out.name = version_name(out.tag);
        out.notes = text(saved, "notes");
        out.page = std::string(RELEASE_BASE) + "/tag/" + out.tag;
        out.published = text(saved, "published");
        out.size = saved["size"] ? saved["size"].as<uint64_t>(0) : 0;
        if (saved["nro"] && saved["nro"].as<bool>(false))
            out.nro_url = std::string(RELEASE_BASE) + "/download/" + out.tag + "/vista.nro";
        if (saved["sig"] && saved["sig"].as<bool>(false))
            out.sig_url = std::string(RELEASE_BASE) + "/download/" + out.tag + "/vista.nro.sig";
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

void save(const std::string &cache_dir, const Release &release, int64_t checked) {
    YAML::Emitter out;
    out << YAML::BeginMap;
    out << YAML::Key << "checked" << YAML::Value << checked;
    out << YAML::Key << "tag" << YAML::Value << release.tag;
    out << YAML::Key << "published" << YAML::Value << release.published;
    out << YAML::Key << "size" << YAML::Value << release.size;
    out << YAML::Key << "nro" << YAML::Value << !release.nro_url.empty();
    out << YAML::Key << "sig" << YAML::Value << !release.sig_url.empty();
    out << YAML::Key << "notes" << YAML::Value << YAML::Literal << release.notes;
    out << YAML::EndMap;
    std::error_code error;
    fs::create_directories(cache_dir, error);
    std::ofstream file(saved_path(cache_dir), std::ios::binary | std::ios::trunc);
    file << out.c_str() << "\n";
}

uint32_t rd32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 | static_cast<uint32_t>(p[3]) << 24;
}

// The card's package3: its kernel's and Loader's SHA-256 (the first `digits`),
// and whether its Loader is Xenosphere's (it names the vita32/big32 processes).
bool read_package3(size_t digits, std::string &kernel, std::string &loader, bool &xenosphere_loader) {
    std::ifstream file(PACKAGE3, std::ios::binary);
    if (!file)
        return false;
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (data.size() < 0x40 || data.size() > (64u << 20) || std::memcmp(data.data(), "PK31", 4) != 0 || std::memcmp(data.data() + 0x20, "FSS0", 4) != 0)
        return false;
    const uint32_t table = rd32(data.data() + 0x2C), count = rd32(data.data() + 0x30);
    if (count > 64 || table + 32ull * count > data.size())
        return false;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *entry = data.data() + table + 32 * i;
        const uint32_t offset = rd32(entry), size = rd32(entry + 4);
        char name[17] = {};
        std::memcpy(name, entry + 16, 16);
        if (static_cast<uint64_t>(offset) + size > data.size())
            return false;
        const bool is_kernel = std::strcmp(name, "mesosphere") == 0, is_loader = std::strcmp(name, "Loader") == 0;
        if (!is_kernel && !is_loader)
            continue;
        const std::string hash = switch_download::sha256_hex(data.data() + offset, size).substr(0, digits);
        if (is_kernel)
            kernel = hash;
        else {
            loader = hash;
            const std::string_view bytes(reinterpret_cast<const char *>(data.data() + offset), size);
            xenosphere_loader = bytes.find("vita32") != std::string_view::npos || bytes.find("big32") != std::string_view::npos;
        }
    }
    return !kernel.empty() && !loader.empty();
}

void check_xenosphere(const std::string &cache_dir, bool online, bool vita_layout, Status &s) {
    if (s.atmosphere.empty())
        return;
    const fs::path saved = fs::path(cache_dir) / "xenosphere_ids.json";
    std::string ids;
    if (online) {
        std::vector<uint8_t> body;
        std::string why;
        if (switch_download::https_get(XENOSPHERE_IDS, body, {}, why, 1u << 20)) {
            ids.assign(body.begin(), body.end());
            std::error_code error;
            fs::create_directories(cache_dir, error);
            std::ofstream(saved, std::ios::binary | std::ios::trunc) << ids;
        } else {
            LOG_INFO("Software update: Xenosphere's list not fetched ({})", why);
        }
    }
    if (ids.empty()) {
        std::ifstream file(saved, std::ios::binary);
        ids.assign((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    }
    if (ids.empty())
        return;
    size_t digits = 16;
    std::vector<std::pair<std::string, std::string>> mine, all; // (kernel, loader): for this Atmosphère, for any
    try {
        const YAML::Node root = YAML::Load(ids);
        if (root["short"])
            digits = std::clamp<size_t>(root["short"].as<size_t>(16), 8, 64);
        for (const YAML::Node &entry : root["xenosphere"]) {
            const std::string tag = text(entry, "tag"), kernel = text(entry, "kernel"), loader = text(entry, "loader");
            if (kernel.empty() || loader.empty())
                continue;
            all.emplace_back(kernel, loader);
            if (tag.substr(0, tag.find('-')) == s.atmosphere)
                mine.emplace_back(kernel, loader);
        }
    } catch (const std::exception &e) {
        LOG_WARN("Software update: Xenosphere's list was not understood ({})", e.what());
        return;
    }
    std::string kernel, loader;
    bool xenosphere_loader = false;
    const bool read = read_package3(digits, kernel, loader, xenosphere_loader);
    const bool listed = read && std::find(all.begin(), all.end(), std::make_pair(kernel, loader)) != all.end();
    if (listed && vita_layout) {
        s.xenosphere = Xenosphere::newest;
    } else if (vita_layout && read && xenosphere_loader && !mine.empty()) {
        // Xenosphere, but a build its releases no longer have: an older one.
        s.xenosphere = Xenosphere::older;
        std::vector<std::string> kernels;
        for (const auto &entry : mine)
            kernels.push_back(entry.first);
        std::sort(kernels.begin(), kernels.end());
        s.xenosphere_key = "older:" + s.atmosphere;
        for (const std::string &k : kernels)
            s.xenosphere_key += ":" + k;
    } else if (!vita_layout && !(read && xenosphere_loader) && !mine.empty()) {
        // Atmosphère without it (an update of Atmosphère puts its own package3 back).
        s.xenosphere = Xenosphere::missing;
        s.xenosphere_key = "missing:" + s.atmosphere;
    }
    LOG_INFO("Software update: Atmosphère {}, package3 {} (kernel {}, Loader {}{}), {} Xenosphere build(s) for it: {}", s.atmosphere,
        read ? "read" : "not read", kernel.empty() ? "-" : kernel, loader.empty() ? "-" : loader, xenosphere_loader ? ", Xenosphere's" : "", mine.size(),
        s.xenosphere == Xenosphere::newest  ? "the newest build"
            : s.xenosphere == Xenosphere::older ? "an older build"
            : s.xenosphere == Xenosphere::missing ? "not running Xenosphere"
                                                  : "nothing to say");
}

// vista.nro.sig: four lines signed, then the signature (hex).
//   Vista update
//   version 1.0.0-rc3
//   size 54019628
//   sha256 <64 hex digits>
//   signature <128 hex digits>
struct Signed {
    std::string version, sha256;
    uint64_t size = 0;
};

bool from_hex(const std::string &hex, std::vector<uint8_t> &out) {
    if (hex.size() % 2)
        return false;
    out.clear();
    for (size_t i = 0; i < hex.size(); i += 2) {
        const auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
        const int hi = digit(hex[i]), lo = digit(hex[i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        out.push_back(static_cast<uint8_t>(hi * 16 + lo));
    }
    return true;
}

bool verify_signature(const std::string &file, Signed &out, std::string &why) {
    const size_t at = file.find("\nsignature ");
    if (!file.starts_with("Vista update\n") || at == std::string::npos) {
        why = "it is not a Vista update signature";
        return false;
    }
    const std::string message = file.substr(0, at + 1);
    std::string hex = file.substr(at + 11);
    while (!hex.empty() && std::isspace(static_cast<unsigned char>(hex.back())))
        hex.pop_back();
    std::vector<uint8_t> signature;
    if (!from_hex(hex, signature) || signature.size() != 64) {
        why = "its signature is not readable";
        return false;
    }
    const bool good = std::any_of(std::begin(UPDATE_KEYS), std::end(UPDATE_KEYS), [&](const uint8_t (&update_key)[32]) {
        EVP_PKEY *key = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, update_key, sizeof(update_key));
        EVP_MD_CTX *ctx = EVP_MD_CTX_new();
        const bool signed_with_it = key && ctx && EVP_DigestVerifyInit(ctx, nullptr, nullptr, nullptr, key) == 1
            && EVP_DigestVerify(ctx, signature.data(), signature.size(), reinterpret_cast<const unsigned char *>(message.data()), message.size()) == 1;
        EVP_MD_CTX_free(ctx);
        EVP_PKEY_free(key);
        return signed_with_it;
    });
    if (!good) {
        why = "it is not signed with Vista's key";
        return false;
    }
    std::istringstream lines(message);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.starts_with("version "))
            out.version = line.substr(8);
        else if (line.starts_with("size "))
            out.size = std::strtoull(line.c_str() + 5, nullptr, 10);
        else if (line.starts_with("sha256 "))
            out.sha256 = line.substr(7);
    }
    if (out.version.empty() || !out.size || out.sha256.size() != 64) {
        why = "its signed lines are incomplete";
        return false;
    }
    return true;
}

} // namespace

std::string version_name(const std::string &tag) {
    const Version v = parse_version(tag);
    return v.ok ? shown(v) : tag;
}

std::string current_name() {
    const std::string name = shown(current_version());
    return VISTA_BETA ? name + " beta (r" + std::to_string(VISTA_BETA) + ")" : name;
}

// ---------------------------------------------------------------------------

Checker::~Checker() {
    if (m_thread.joinable())
        m_thread.join();
}

void Checker::start(const std::string &cache_dir, bool online, bool vita_layout, const std::string &atmosphere, int fresh) {
    if (m_busy)
        return;
    if (m_thread.joinable())
        m_thread.join();
    m_busy = true;
    m_thread = std::thread([this, cache_dir, online, vita_layout, atmosphere, fresh] {
        try {
            run(cache_dir, online, vita_layout, atmosphere, fresh);
        } catch (const std::exception &e) {
            LOG_ERROR("Software update: {}", e.what());
        }
        m_busy = false;
    });
}

bool Checker::take(Status &out) {
    const std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_ready)
        return false;
    m_ready = false;
    out = m_status;
    return true;
}

void Checker::run(std::string cache_dir, bool online, bool vita_layout, std::string atmosphere, int fresh) {
    Status s;
    s.atmosphere = std::move(atmosphere);
    Release release;
    int64_t checked = 0;
    bool have = load_saved(cache_dir, release, checked);
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    if (online && (!have || now - checked >= fresh || now < checked)) {
        Release fetched;
        std::string why;
        if (fetch_release(fetched, why)) {
            release = std::move(fetched);
            checked = now;
            have = true;
            save(cache_dir, release, checked);
        } else {
            LOG_INFO("Software update: GitHub not reached ({}){}", why, have ? "; its last answer stands" : "");
        }
    }
    if (have) {
        s.reached = true;
        s.checked = checked;
        s.release = release;
        const Version newest = parse_version(release.tag);
        s.newer = newest.ok && compare(newest, current_version()) > 0;
        s.installable = s.newer && !release.nro_url.empty() && !release.sig_url.empty();
        s.current = newest.ok && compare(newest, current_version()) == 0;
        LOG_INFO("Software update: this is Vista {}; GitHub's newest is {} ({}){}", current_name(), release.name, release.tag,
            !s.newer ? ", nothing newer" : s.installable ? ", newer: it installs here" : ", newer, without a signature: from GitHub by hand");
    } else {
        LOG_INFO("Software update: this is Vista {}; {}", current_name(), online ? "GitHub did not answer" : "offline, nothing asked");
    }
    check_xenosphere(cache_dir, online, vita_layout, s);
    const std::lock_guard<std::mutex> lock(m_mutex);
    m_status = std::move(s);
    m_ready = true;
}

// ---------------------------------------------------------------------------

Updater::~Updater() {
    if (m_thread.joinable())
        m_thread.join();
}

bool Updater::start(const Release &release) {
    if (!m_done)
        return false;
    if (m_thread.joinable())
        m_thread.join();
    m_done = false;
    m_ok = false;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_progress = -1.f;
        m_label = "Checking";
        m_message.clear();
    }
    m_thread = std::thread([this, release] {
        bool ok = false;
        try {
            ok = run(release);
        } catch (const std::exception &e) {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_message = e.what();
        }
        m_ok = ok;
        m_done = true;
    });
    return true;
}

bool Updater::finished(bool &ok) {
    if (!m_done)
        return false;
    ok = m_ok;
    return true;
}

float Updater::progress(std::string &label) {
    const std::lock_guard<std::mutex> lock(m_mutex);
    label = m_label;
    return m_progress;
}

std::string Updater::message() {
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_message;
}

void Updater::set(float progress, const std::string &label) {
    const std::lock_guard<std::mutex> lock(m_mutex);
    m_progress = progress;
    m_label = label;
}

bool Updater::run(Release release) {
    const auto fail = [this, &release](const std::string &why) {
        LOG_ERROR("Software update: Vista {} not installed: {}", release.name, why);
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_message = why;
        return false;
    };
    if (release.nro_url.empty() || release.sig_url.empty())
        return fail("This release has no vista.nro with a signature, so it can't install here. Get it from its page on GitHub.");

    // First what it says it is, signed.
    std::vector<uint8_t> body;
    std::string why;
    if (!switch_download::https_get(release.sig_url, body, {}, why, 16384))
        return fail("Its signature could not be downloaded (" + why + ").");
    Signed sig;
    if (!verify_signature(std::string(body.begin(), body.end()), sig, why))
        return fail("Its signature does not check out: " + why + ". Nothing was changed.");
    const Version version = parse_version(sig.version);
    if (!version.ok || compare(version, parse_version(release.tag)) != 0)
        return fail("Its signature is for another version (" + sig.version + "). Nothing was changed.");
    if (compare(version, current_version()) <= 0)
        return fail("It is not newer than this Vista. Nothing was changed.");
    if (release.size && release.size != sig.size)
        return fail("GitHub's vista.nro is not the size its signature says. Nothing was changed.");

    char nro_path[FS_MAX_PATH + 16] = {};
    switch32_vista_nro(nro_path, sizeof(nro_path));
    const std::string nro = nro_path, fresh = nro + ".new", old = nro + ".old";
    LOG_INFO("Software update: downloading Vista {} ({} bytes, signature checked) for {}", release.name, sig.size, nro);

    set(0.f, "Downloading");
    const uint64_t size = sig.size;
    const bool downloaded = switch_download::https_download_file(release.nro_url, fresh, size, sig.sha256,
        [this, size](uint64_t done, uint64_t total) {
            const uint64_t whole = total ? total : size;
            set(whole ? 0.85f * static_cast<float>(std::min(done, whole)) / static_cast<float>(whole) : 0.f, "Downloading");
            return true;
        },
        why);
    if (!downloaded)
        return fail("The download did not finish (" + why + "). Nothing was changed.");

    // The new NRO in the old one's place: from here a start from the Homebrew
    // Menu or the icon installs it, if this install is cut short.
    set(0.85f, "Installing");
    std::remove(old.c_str());
    std::error_code error;
    const bool had = fs::exists(nro, error);
    if (had && std::rename(nro.c_str(), old.c_str()) != 0) {
        std::remove(fresh.c_str());
        return fail(nro + " could not be replaced. Nothing was changed.");
    }
    if (std::rename(fresh.c_str(), nro.c_str()) != 0) {
        if (had)
            std::rename(old.c_str(), nro.c_str());
        std::remove(fresh.c_str());
        return fail(nro + " could not be replaced. Nothing was changed.");
    }
    std::remove(old.c_str());

    char reason[512] = {};
    const auto step = [](void *user, int done, int total) {
        auto *self = static_cast<Updater *>(user);
        self->set(0.85f + 0.15f * static_cast<float>(done) / static_cast<float>(std::max(total, 1)), "Installing");
    };
    if (switch32_install_from_nro(nro.c_str(), step, this, reason, sizeof(reason)) != 0)
        return fail("The new vista.nro is on the SD card, but installing it did not finish (" + std::string(reason)
            + "). Close Vista and start it again: the update finishes then.");
    set(1.f, "Restarting");
    LOG_INFO("Software update: Vista {} installed; restarting into it", release.name);
    return true;
}

} // namespace switch_update
