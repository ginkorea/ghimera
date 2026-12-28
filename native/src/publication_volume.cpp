#include "publication_policy.hpp"

#include <sys/stat.h>
#include <sys/statvfs.h>

#include "private_store.hpp"
#include "record_json.hpp"
#include "strict.hpp"

namespace ghn::publication {
namespace {
namespace fs = std::filesystem;
using ai::fields;
using json::Value;
constexpr long long ceiling = 1LL << 56;

struct Usage {
    long long allocated = 0, files = 0, length = 0, directories = 0, databases = 0, wal = 0, scratch = 0;
    void add(const fs::path& path, const struct stat& s) {
        const auto bytes = s.st_blocks * 512LL;
        if (S_ISDIR(s.st_mode)) {
            directories += bytes;
            return;
        }
        if (!S_ISREG(s.st_mode)) return;
        ++files;
        length += s.st_size;
        allocated += bytes;
        const auto name = path.filename().string();
        if (name.ends_with("-wal") || name.ends_with("-shm") || name.ends_with("-journal"))
            wal += bytes;
        else if (name.ends_with(".sqlite") || name.ends_with(".sqlite3") || name.ends_with(".db"))
            databases += bytes;
        else if (name.starts_with(".partial-") || name.find(".tmp") != name.npos)
            scratch += bytes;
    }
};

struct stat identify(const fs::path& root) {
    refuse_symlinks(root);
    check_private_directory(root);
    struct stat s{};
    require(!::lstat(root.c_str(), &s) && S_ISDIR(s.st_mode), "volume_unavailable");
    return s;
}

bool contains(const fs::path& parent, const fs::path& child) {
    auto part = child.lexically_relative(parent);
    return !part.empty() && *part.begin() != "..";
}
}  // namespace

void Policy::configure_volumes(const Value& input) {
    require(input.is_array() && input.size() && input.size() <= 32, "invalid_storage_volumes");
    std::map<std::string, fs::path> available{{"state", state}, {"out", out}};
    if (!research.empty()) available.emplace("research", research);
    if (!originals.empty()) available.emplace("originals", originals);
    std::set<std::string> ids, stores;
    std::vector<fs::path> roots;
    for (const auto& entry : input.as_array()) {
        strict::Model m(entry, "volume");
        Volume v;
        v.id = m.str("id", "", true);
        require(identifier(v.id) && ids.insert(v.id).second, "invalid_volume_id");
        v.max_bytes = m.integer("max_bytes", 0, 0, ceiling);
        v.max_files = m.integer("max_files", 0, 0, 1LL << 40);
        v.min_free_bytes = m.integer("min_free_bytes", 256LL << 20, 0, ceiling);
        v.min_free_inodes = m.integer("min_free_inodes", 256, 0, 1LL << 40);
        v.workspace_bytes = m.integer("workspace_bytes", 32LL << 20, 0, ceiling);
        v.reserve_bytes = m.integer("reserve_bytes", 0, 0, ceiling);
        v.reserve_files = m.integer("reserve_files", 0, 0, 1LL << 40);
        v.max_scan_entries = m.integer("max_scan_entries", 250000, 1, 10000000);
        require((!v.max_bytes || v.reserve_bytes < v.max_bytes) && (!v.max_files || v.reserve_files < v.max_files),
                "invalid_storage_reserve");
        if (const auto* selected = m.get("stores")) {
            require(selected->is_array(), "invalid_storage_volume");
            for (const auto& name : selected->as_array()) {
                require(name.is_string() && available.contains(name.as_string()) &&
                            stores.insert(name.as_string()).second,
                        "invalid_storage_store");
                v.roots.emplace(name.as_string(), available.at(name.as_string()));
            }
        }
        if (const auto* extra = m.get("extra")) {
            require(extra->is_object() && extra->size() <= 32, "invalid_storage_extra");
            for (const auto& [key, val] : extra->members()) {
                require(identifier(key) && !available.contains(key) && stores.insert(key).second && val.is_string(),
                        "invalid_storage_extra");
                const fs::path dir(val.as_string());
                require(dir.is_absolute() && !dir.filename().empty() && dir == dir.lexically_normal() &&
                            val.as_string().find('\0') == std::string::npos,
                        "invalid_storage_root");
                v.roots.emplace(key, dir);
            }
        }
        m.finish();
        require(!v.roots.empty(), "empty_storage_volume");
        for (const auto& [_, dir] : v.roots) {
            for (const auto& root : roots)
                require(!contains(root, dir) && !contains(dir, root), "overlapping_storage_volumes");
        }
        for (const auto& [_, dir] : v.roots)
            roots.push_back(dir);
        volumes.push_back(std::move(v));
    }
    for (const auto& [name, _] : available)
        require(stores.contains(name), "unaccounted_store");
}

Value Volume::review() const {
    auto pinned = Value::object();
    const auto device = identify(roots.begin()->second).st_dev;
    for (const auto& [name, root] : roots) {
        auto s = identify(root);
        require(s.st_dev == device, "split_storage_volume");
        pinned.set(name,
                   ai::content_digest_of(fields({{"path", root.string()}, {"device", s.st_dev}, {"inode", s.st_ino}})));
    }
    return fields({{"id", id},
                   {"stores", pinned},
                   {"max_bytes", max_bytes},
                   {"max_files", max_files},
                   {"reserve_bytes", reserve_bytes},
                   {"reserve_files", reserve_files},
                   {"workspace_bytes", workspace_bytes},
                   {"min_free_bytes", min_free_bytes},
                   {"min_free_inodes", min_free_inodes},
                   {"max_scan_entries", max_scan_entries}});
}

bool Volume::applies(const std::string& mode) const {
    for (const auto& [key, _] : roots) {
        if (key == "out" && (mode == "mission" || mode == "research")) continue;
        if (key == "research" && mode != "research") continue;
        return true;
    }
    return false;
}

Value Volume::inspect() const {
    const auto& base = roots.begin()->second;
    const auto device = identify(base).st_dev;
    struct statvfs info{};
    require(!::statvfs(base.c_str(), &info), "volume_unavailable");
    const auto free = static_cast<long long>(info.f_bavail) * static_cast<long long>(info.f_frsize);
    const auto inodes = static_cast<long long>(info.f_favail);
    auto result = review();
    Usage used;
    long long remaining = max_scan_entries;
    std::set<fs::path> counted;
    for (const auto& [_, root] : roots) {
        if (!counted.insert(root).second) continue;
        bool included = false;
        for (const auto& entry : roots)
            if (root != entry.second && contains(entry.second, root)) included = true;
        if (included) continue;
        used.add(root, identify(root));
        for (const auto& entry : fs::recursive_directory_iterator(root)) {
            require(remaining-- > 0, "volume_scan_limit");
            struct stat s{};
            if (::lstat(entry.path().c_str(), &s)) {
                if (errno == ENOENT) continue;
                throw Refusal("volume_unavailable");
            }
            require(s.st_dev == device && !S_ISLNK(s.st_mode), "ambiguous_storage_volume");
            used.add(entry.path(), s);
        }
    }
    std::string reason;
    if (free < min_free_bytes + workspace_bytes + reserve_bytes)
        reason = "storage_reserve";
    else if (info.f_files && inodes < min_free_inodes + reserve_files)
        reason = "storage_inodes";
    else if (max_bytes && used.allocated + used.directories + reserve_bytes >= max_bytes)
        reason = "storage_bytes";
    else if (max_files && used.files + reserve_files >= max_files)
        reason = "storage_files";
    result.set("files", used.files);
    result.set("logical_bytes", used.length);
    result.set("allocated_bytes", used.allocated);
    result.set("directory_bytes", used.directories);
    result.set("sqlite_bytes", used.databases);
    result.set("journal_bytes", used.wal);
    result.set("temporary_bytes", used.scratch);
    result.set("free_bytes", free);
    result.set("fixed_inode_pool", info.f_files != 0);
    if (info.f_files) result.set("free_inodes", inodes);
    result.set("pressure", !reason.empty());
    result.set("reason", reason);
    return result;
}

Value Policy::usage() const {
    auto result = Value::array();
    for (const auto& v : volumes)
        result.push(v.inspect());
    return result;
}

std::string Policy::pressure(const std::string& mode) const {
    if (volumes.empty()) return {};
    try {
        check_active();
        for (const auto& v : volumes)
            if (v.applies(mode)) {
                const auto reason = v.inspect().str("reason");
                if (!reason.empty()) return reason;
            }
    } catch (const Refusal& e) {
        return identifier(e.what()) ? e.what() : "storage_unavailable";
    } catch (const std::exception&) {
        return "storage_unavailable";
    }
    return {};
}
}  // namespace ghn::publication
