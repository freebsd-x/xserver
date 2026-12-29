#pragma once
// An app's bundle put into the apps folder. The new one is all there before the old one goes:
// with a full disk, or a source that can't be read, what was installed stays as it was.

#include <filesystem>
#include <functional>
#include <string>

namespace fbx::xserver {

// Copies the folder `from` (its manifest says `id`) to `apps`/its name. "" once it's there,
// else why not, said plainly. `id_of`: the identifier in a bundle's manifest, "" if it has none.
inline std::string installBundle(const std::filesystem::path& from, const std::filesystem::path& apps, const std::string& id,
                                 const std::function<std::string(const std::filesystem::path&)>& id_of) noexcept try {
    namespace fs = std::filesystem;
    // (A link's file would be copied into the app's own folder, whatever it is: a private key.)
    for (const auto& e : fs::recursive_directory_iterator(from))
        if (e.is_symlink()) return "Its package has a link to another place in it.";
    fs::create_directories(apps);                            // (the user's folder may be new)
    const std::string name = from.filename().string();
    const fs::path dest = apps / name, made = apps / ("." + name + ".new"), was = apps / ("." + name + ".old");
    const bool there = fs::exists(fs::symlink_status(dest));
    if (there) {
        std::error_code ec;
        if (fs::equivalent(from, dest, ec)) return {};       // (it's the one that's installed)
        if (const std::string has = id_of(dest); !has.empty() && has != id) return "Another app is installed in a folder with the same name.";
        if (fs::exists(fs::symlink_status(dest / ".git"))) return "The folder it goes to has an app's source code in it.";
        // (Broken off between the two renames below, last time: the old one is still the app.)
    } else if (fs::exists(fs::symlink_status(was))) {
        fs::rename(was, dest);
        return installBundle(from, apps, id, id_of);
    }
    fs::remove_all(made);
    try {
        fs::copy(from, made, fs::copy_options::recursive);
        if (there) {
            fs::remove_all(was);
            fs::rename(dest, was);
        }
        std::error_code ec;
        fs::rename(made, dest, ec);
        if (ec) {
            if (there) fs::rename(was, dest);
            throw fs::filesystem_error("rename", ec);
        }
    } catch (...) {
        std::error_code ec;
        fs::remove_all(made, ec);
        throw;
    }
    std::error_code ec;
    fs::remove_all(was, ec);
    return {};
} catch (const std::filesystem::filesystem_error& e) {
    try { return "Copy failed: " + e.code().message(); } catch (...) { return "Copy failed"; }
} catch (...) {
    return "Copy failed";
}

}  // namespace fbx::xserver
