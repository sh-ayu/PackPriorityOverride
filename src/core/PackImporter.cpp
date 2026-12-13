// Pack importer: safe extraction + staging of resource packs.
// Security model: every archive entry is validated BEFORE extraction
// (absolute paths, drive letters, '..', prefix-escape, symlink mode,
// name collisions), declared sizes/ratios are checked up-front, and actual
// extracted bytes are re-checked afterwards with immediate abort+cleanup.

#include "PackImporter.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <set>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <nlohmann/json.hpp>
#include <miniz.h>

#include "Manifest.h"

namespace ppo {

std::string toPackVersionStr(std::vector<int> const& v);

namespace {

using nlohmann::json;
namespace fs = std::filesystem;

constexpr std::uint16_t kUnixFileTypeMask = 0170000;
constexpr std::uint16_t kUnixSymlink      = 0120000;

// ---------- small helpers ----------

std::string lowerStr(std::string_view s) { return toLower(s); }

bool endsWithCi(std::string_view s, std::string_view suffix) {
    if (suffix.size() > s.size()) return false;
    return lowerStr(s.substr(s.size() - suffix.size())) == lowerStr(suffix);
}

std::string pathToUtf8(fs::path const& p) {
    auto u8 = p.u8string();
    return std::string(reinterpret_cast<char const*>(u8.data()), u8.size());
}

fs::path utf8ToPath(std::string_view s) {
    if (s.empty()) return {};
#ifdef _WIN32
    int const needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed > 0) {
        std::wstring wide(static_cast<size_t>(needed), L'\0');
        int const    written =
            MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), wide.data(), needed);
        if (written > 0) {
            wide.resize(static_cast<size_t>(written));
            return fs::path(std::move(wide));
        }
    }
    return {};
#else
    return fs::path(std::u8string_view(reinterpret_cast<char8_t const*>(s.data()), s.size()));
#endif
}

bool isWindowsReservedDeviceName(std::string_view seg) {
    // Strip extension (everything from first '.') because Windows treats CON.txt, NUL.json etc. as devices.
    size_t           dot  = seg.find('.');
    std::string_view base = (dot == std::string_view::npos) ? seg : seg.substr(0, dot);
    // Also strip trailing spaces before checking (even though trailing spaces are separately rejected).
    while (!base.empty() && base.back() == ' ') base.remove_suffix(1);
    std::string low = lowerStr(base);
    if (low == "con" || low == "prn" || low == "aux" || low == "nul") return true;
    if (low.size() == 4) {
        if ((low.compare(0, 3, "com") == 0 || low.compare(0, 3, "lpt") == 0)
            && low[3] >= '1' && low[3] <= '9') {
            return true;
        }
    }
    return false;
}

std::string sanitize(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.'
            || c == '_' || c == '-') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    while (!out.empty() && (out.back() == '.' || out.back() == ' ')) out.pop_back();
    if (out.empty()) out = "pack";
    if (out.size() > 64) out.resize(64);
    while (!out.empty() && (out.back() == '.' || out.back() == ' ')) out.pop_back();
    if (out.empty() || isWindowsReservedDeviceName(out)) out = "pack_" + out;
    return out;
}

// Normalize a zip entry name to a safe relative path. Returns false when the
// entry must be rejected. On success, rel is a '/'-separated relative path.
bool normalizeEntry(std::string const& raw, std::string& rel, std::string& why) {
    if (raw.find('\0') != std::string::npos) {
        why = "NUL byte in path";
        return false;
    }
    for (unsigned char c : raw) {
        if (c < 0x20) {
            why = "control character in path";
            return false;
        }
    }
    std::string s = raw;
    std::replace(s.begin(), s.end(), '\\', '/');
    // Reject absolute paths.
    if (!s.empty() && s[0] == '/') {
        why = "absolute path";
        return false;
    }
    // Reject ':' anywhere (drive letters like C: AND NTFS Alternate Data Streams like file.txt:stream).
    if (s.find(':') != std::string::npos) {
        why = "colon / drive letter / ADS in path";
        return false;
    }
    // Split and drop "." / empty segments (but keep trailing-slash info outside).
    std::vector<std::string> parts;
    size_t                   i = 0;
    while (i <= s.size()) {
        size_t j = s.find('/', i);
        if (j == std::string::npos) j = s.size();
        std::string seg = s.substr(i, j - i);
        if (!seg.empty() && seg != ".") {
            if (seg == "..") {
                why = "'..' segment";
                return false;
            }
            if (seg.back() == '.' || seg.back() == ' ') {
                why = "trailing dot or space in path segment";
                return false;
            }
            if (isWindowsReservedDeviceName(seg)) {
                why = "reserved Windows device name";
                return false;
            }
            parts.push_back(seg);
        }
        i = j + 1;
    }
    if (parts.empty()) {
        why = "empty name";
        return false;
    }
    rel.clear();
    for (size_t k = 0; k < parts.size(); ++k) {
        if (k) rel += '/';
        rel += parts[k];
    }
    return true;
}

bool isSymlinkMode(std::uint32_t externalAttr) {
    std::uint32_t unixMode = (externalAttr >> 16) & 0xFFFFu;
    return (unixMode & kUnixFileTypeMask) == kUnixSymlink;
}

std::uint64_t fileSizeSafe(fs::path const& p) {
    std::error_code ec;
    auto            s = fs::file_size(p, ec);
    return ec ? 0 : static_cast<std::uint64_t>(s);
}

std::int64_t fileMtimeNs(fs::path const& p) {
    std::error_code ec;
    auto            t = fs::last_write_time(p, ec);
    if (ec) return 0;
    return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
}

struct Fingerprint {
    std::uint64_t size  = 0;
    std::int64_t  mtime = 0;
    std::uint64_t count = 0;
};

Fingerprint fingerprintFile(fs::path const& p) {
    Fingerprint f;
    f.size  = fileSizeSafe(p);
    f.mtime = fileMtimeNs(p);
    f.count = 1;
    return f;
}

Fingerprint fingerprintDir(fs::path const& p) {
    Fingerprint   f;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(p, ec); !ec && it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        if (ec) break;
        if (it->is_symlink(ec) || ec) continue; // symlinks are skipped on copy; ignore here
        if (it->is_regular_file(ec)) {
            f.size += fileSizeSafe(it->path());
            f.count += 1;
            f.mtime = (std::max)(f.mtime, fileMtimeNs(it->path()));
        }
    }
    return f;
}

// Prefix check: is candidate inside baseDir (both absolute)?
bool pathInside(fs::path const& baseDir, fs::path const& candidate) {
    std::error_code ec;
    fs::path        base = fs::weakly_canonical(baseDir, ec);
    if (ec || base.empty()) return false;
    fs::path cand = fs::weakly_canonical(candidate, ec);
    if (ec || cand.empty()) return false;
    auto b = base.native();
    auto c = cand.native();
    auto sep = fs::path::preferred_separator;
    while (b.size() > 1 && b.back() == sep) b.pop_back();
    if (c.size() < b.size()) return false;
    if (c.compare(0, b.size(), b) != 0) return false;
    if (c.size() == b.size()) return true;
    return c[b.size()] == sep;
}

bool removeAllSafe(fs::path const& p, std::string& err) {
    std::error_code ec;
    fs::remove_all(p, ec);
    if (ec) {
        err = ec.message();
        return false;
    }
    return true;
}

// Copy a folder pack, skipping symlinks/reparse points (never follow them).
bool copyFolderPack(
    fs::path const&            src,
    fs::path const&            dst,
    std::vector<std::string>&  warnings,
    std::string&               err
) {
    std::error_code ec;
    fs::create_directories(dst, ec);
    if (ec) {
        err = "cannot create dir: " + ec.message();
        return false;
    }
    // Iterative walk so we can prune symlinked dirs.
    std::vector<fs::path> stack{src};
    while (!stack.empty()) {
        fs::path cur = stack.back();
        stack.pop_back();
        fs::directory_iterator it(cur, ec);
        if (ec) {
            err = "cannot list dir: " + ec.message();
            return false;
        }
        for (auto const& de : it) {
            std::error_code ec2;
            fs::path        rel = fs::relative(de.path(), src, ec2);
            if (ec2) {
                err = "cannot relativize path";
                return false;
            }
            fs::path target = dst / rel;
            bool     isLink = de.is_symlink(ec2);
            if (!ec2 && isLink) {
                warnings.emplace_back("skipped symlink: " + pathToUtf8(rel));
                continue;
            }
            if (de.is_directory(ec2) && !ec2) {
                fs::create_directories(target, ec2);
                if (ec2) {
                    err = "cannot create dir: " + ec2.message();
                    return false;
                }
                stack.push_back(de.path());
            } else if (de.is_regular_file(ec2) && !ec2) {
                fs::copy_file(de.path(), target, fs::copy_options::overwrite_existing, ec2);
                if (ec2) {
                    err = "copy failed: " + ec2.message();
                    return false;
                }
            } else {
                warnings.emplace_back("skipped special file: " + pathToUtf8(rel));
            }
        }
    }
    return true;
}

std::string readFileText(fs::path const& p, bool& ok) {
    ok = false;
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF
        && static_cast<unsigned char>(s[1]) == 0xBB && static_cast<unsigned char>(s[2]) == 0xBF) {
        s.erase(0, 3);
    }
    ok = true;
    return s;
}

std::FILE* openFilePortable(fs::path const& p, char const* modeAscii, wchar_t const* modeWide) {
    std::FILE* fp = nullptr;
#ifdef _WIN32
    (void)modeAscii;
    _wfopen_s(&fp, p.c_str(), modeWide);
#else
    (void)modeWide;
    fp = std::fopen(p.c_str(), modeAscii);
#endif
    return fp;
}

struct StreamExtractCtx {
    std::FILE*    fp            = nullptr;
    std::uint64_t entryWritten  = 0;
    std::uint64_t totalWritten  = 0;
    std::uint64_t maxEntryBytes = 0;
    std::uint64_t maxTotalBytes = 0;
    bool          limitExceeded = false;
    bool          ioError       = false;
};

size_t streamExtractWriteCallback(void* opaque, mz_uint64 /*file_ofs*/, void const* pBuf, size_t n) {
    auto* ctx = static_cast<StreamExtractCtx*>(opaque);
    if (!ctx || !ctx->fp) return 0;
    if (n == 0) return 0;
    if (n > ctx->maxEntryBytes - ctx->entryWritten || n > ctx->maxTotalBytes - ctx->totalWritten) {
        ctx->limitExceeded = true;
        return 0; // aborts miniz decompression immediately
    }
    size_t const written = std::fwrite(pBuf, 1, n, ctx->fp);
    ctx->entryWritten += written;
    ctx->totalWritten += written;
    if (written != n) {
        ctx->ioError = true;
        return written;
    }
    return written;
}

// ---------- managed-state ----------

struct ManagedEntry {
    std::string   source;
    std::uint64_t size  = 0;
    std::int64_t  mtime = 0;
    std::uint64_t count = 0;
    std::string   uuid;
};

using ManagedMap = std::map<std::string, ManagedEntry>; // dirname -> entry

ManagedMap loadManaged(fs::path const& stageDir, std::vector<std::string>& warnings) {
    ManagedMap m;
    bool       ok  = false;
    std::string txt = readFileText(stageDir / kManagedFileName, ok);
    if (!ok || txt.empty()) return m;
    try {
        json doc = json::parse(txt);
        if (!doc.is_object()) return m;
        auto it = doc.find("dirs");
        if (it == doc.end() || !it->is_object()) return m;
        for (auto const& [k, v] : it->items()) {
            if (!v.is_object()) continue;
            ManagedEntry e;
            if (auto s = v.find("source"); s != v.end() && s->is_string()) e.source = s->get<std::string>();
            if (auto s = v.find("size"); s != v.end() && s->is_number()) e.size = s->get<std::uint64_t>();
            if (auto s = v.find("mtime"); s != v.end() && s->is_number()) e.mtime = s->get<std::int64_t>();
            if (auto s = v.find("count"); s != v.end() && s->is_number()) e.count = s->get<std::uint64_t>();
            if (auto s = v.find("uuid"); s != v.end() && s->is_string()) e.uuid = s->get<std::string>();
            if (!e.source.empty()) m[k] = e;
        }
    } catch (std::exception const& e) {
        warnings.emplace_back(std::string("managed state corrupt, rebuilding: ") + e.what());
    }
    return m;
}

bool saveManaged(fs::path const& stageDir, ManagedMap const& m, std::string& err) {
    json doc;
    doc["version"] = 1;
    json dirs      = json::object();
    for (auto const& [k, v] : m) {
        dirs[k] = {{"source", v.source},
                   {"size", v.size},
                   {"mtime", v.mtime},
                   {"count", v.count},
                   {"uuid", v.uuid}};
    }
    doc["dirs"] = dirs;
    fs::path tmp = stageDir / ".ppo_managed.json.tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) {
            err = "cannot write managed state";
            return false;
        }
        f << doc.dump(2);
        f.flush();
        if (!f) {
            err = "cannot write managed state";
            return false;
        }
    }
    std::error_code ec;
    fs::rename(tmp, stageDir / kManagedFileName, ec);
    if (ec) {
        err = ec.message();
        return false;
    }
    return true;
}

std::string stagedDirName(std::string const& packName, std::string const& uuid) {
    std::string base = sanitize(packName);
    std::string uuid8 = uuid.size() >= 8 ? uuid.substr(0, 8) : uuid;
    return base + "_" + uuid8;
}

} // namespace

ImportResult importPacks(ImportOptions const& opts) {
    ImportResult res;
    try {
    std::error_code ec;

    fs::create_directories(opts.stageDir, ec);
    if (ec) {
        res.errors.emplace_back("cannot create staging dir: " + ec.message());
        return res;
    }

    ManagedMap managed = loadManaged(opts.stageDir, res.warnings);

    // Global kill switch: remove everything we manage (unless an in-world
    // rescan asked to defer deletions to the next startup).
    if (!opts.enabled) {
        ManagedMap kept;
        if (opts.keepRemoved) {
            res.warnings.emplace_back(
                "in-world rescan: keeping all staged dirs on disk, cleanup deferred to next startup"
            );
            return res;
        }
        for (auto const& [dir, e] : managed) {
            std::string err;
            if (!removeAllSafe(opts.stageDir / utf8ToPath(dir), err)) {
                res.warnings.emplace_back("cleanup " + dir + " failed: " + err);
                kept[dir] = e;
            }
        }
        std::string err;
        if (!saveManaged(opts.stageDir, kept, err)) res.errors.emplace_back(err);
        return res;
    }

    if (!fs::exists(opts.srcDir, ec)) {
        fs::create_directories(opts.srcDir, ec);
        if (ec) res.warnings.emplace_back("cannot create packs dir: " + ec.message());
    }

    // Priority rank: lower index = higher priority.
    std::map<std::string, size_t> rank; // lowercased source -> rank
    for (size_t i = 0; i < opts.priorityOrder.size(); ++i) {
        std::string k = lowerStr(opts.priorityOrder[i]);
        if (!rank.count(k)) rank[k] = i;
    }
    auto rankOf = [&](std::string const& source, size_t enumIdx) -> std::pair<size_t, size_t> {
        auto it = rank.find(lowerStr(source));
        if (it != rank.end()) return {0, it->second};
        return {1, enumIdx};
    };

    // Enumerate sources deterministically.
    struct SourceItem {
        fs::path    path;
        std::string name;
        bool        isDir;
        Fingerprint fp;
    };
    std::vector<SourceItem> items;
    fs::directory_iterator it(opts.srcDir, ec);
    if (!ec) {
        for (auto const& de : it) {
            std::string name = pathToUtf8(de.path().filename());
            std::error_code ec2;
            bool            isDir = de.is_directory(ec2);
            if (ec2) continue;
            if (isDir) {
                items.push_back({de.path(), name, true, fingerprintDir(de.path())});
            } else if (de.is_regular_file(ec2) && !ec2) {
                if (endsWithCi(name, ".mcpack") || endsWithCi(name, ".zip")) {
                    items.push_back({de.path(), name, false, fingerprintFile(de.path())});
                } else if (lowerStr(name) == "readme.txt") {
                    // Mod-generated instruction file in packs/: ignore silently.
                } else {
                    res.warnings.emplace_back("ignored non-pack file in packs/: " + name);
                }
            }
        }
    } else {
        res.warnings.emplace_back("cannot list packs dir: " + ec.message());
    }
    std::sort(items.begin(), items.end(), [](auto const& a, auto const& b) { return a.name < b.name; });

    // uuid -> index into res.packs (winner so far)
    std::map<std::string, size_t> uuidWinner;
    std::set<std::string>         usedDirs;
    ManagedMap                    nextManaged;
    std::map<std::string, Fingerprint> fpBySource;
    for (auto const& s : items) fpBySource[s.name] = s.fp;

    auto uniqueStagedName = [&](std::string const& want, std::string const& uuid) {
        std::string cand = want;
        int         n    = 2;
        std::error_code exEc;
        while (usedDirs.count(cand)
               || (fs::exists(opts.stageDir / utf8ToPath(cand), exEc) && !managed.count(cand)
                   && cand != want)) { // avoid clobbering unmanaged dirs
            cand = want + "_" + std::to_string(n++);
        }
        // If an unmanaged dir blocks our name, suffix instead of deleting.
        if (fs::exists(opts.stageDir / utf8ToPath(cand), exEc) && !managed.count(cand) && !usedDirs.count(cand)) {
            cand = want + "_2";
            while (usedDirs.count(cand) || fs::exists(opts.stageDir / utf8ToPath(cand), exEc)) cand += "_x";
        }
        (void)uuid;
        return cand;
    };

    size_t enumIdx = 0;
    for (auto const& src : items) {
        size_t myEnum = enumIdx++;
        // Fast path: unchanged fingerprint -> reuse staged dir.
        bool reused = false;
        for (auto const& [dir, e] : managed) {
            if (e.source != src.name) continue;
            Fingerprint const& f = src.fp;
            fs::path const     dirPath = opts.stageDir / utf8ToPath(dir);
            std::error_code    exEc;
            if (e.size == f.size && e.mtime == f.mtime && e.count == f.count
                && fs::exists(dirPath, exEc) && !exEc) {
                // Re-parse manifest from staged dir for metadata.
                bool        ok  = false;
                std::string txt = readFileText(dirPath / "manifest.json", ok);
                if (!ok) {
                    res.warnings.emplace_back(src.name + ": staged manifest unreadable, re-importing");
                    break;
                }
                ManifestParseResult mp = parseManifest(txt);
                if (!mp.ok) {
                    res.warnings.emplace_back(src.name + ": staged manifest invalid, re-importing");
                    break;
                }
                // Duplicate check on reuse path as well.
                std::string uuid = mp.manifest.headerUuid;
                auto        wit  = uuidWinner.find(uuid);
                if (wit != uuidWinner.end()) {
                    StagedPack& win = res.packs[wit->second];
                    auto nr = rankOf(src.name, myEnum), wr = rankOf(win.source, 0);
                    if (nr < wr) {
                        res.warnings.emplace_back(
                            src.name + ": duplicate UUID " + uuid + ", replaces lower-priority "
                            + win.source
                        );
                        std::string const oldDir        = pathToUtf8(win.stagedPath.filename());
                        fs::path const    oldStagedPath = win.stagedPath;
                        if (oldDir != dir) {
                            if (opts.keepRemoved) {
                                res.warnings.emplace_back(
                                    "in-world rescan: keeping replaced dir " + oldDir
                                    + " on disk, cleanup deferred to next startup"
                                );
                            } else {
                                std::string rmErr;
                                removeAllSafe(oldStagedPath, rmErr);
                                usedDirs.erase(oldDir);
                                nextManaged.erase(oldDir);
                            }
                        }
                        win.aliases.push_back(win.source);
                        // Rebuild winner record in place.
                        StagedPack np;
                        np.source     = src.name;
                        np.aliases    = win.aliases;
                        np.uuid       = uuid;
                        np.version    = mp.manifest.headerVersion.asString();
                        np.name       = mp.manifest.name;
                        np.stagedPath = dirPath;
                        for (auto const& d : mp.manifest.dependencies) {
                            np.dependencies.push_back(
                                d.isModule ? ("module:" + d.moduleName) : d.uuid
                            );
                        }
                        win              = std::move(np);
                        nextManaged[dir] = {src.name, f.size, f.mtime, f.count, uuid};
                        usedDirs.insert(dir);
                    } else {
                        res.warnings.emplace_back(
                            src.name + ": duplicate UUID " + uuid + ", skipped (lower priority than "
                            + win.source + ")"
                        );
                        win.aliases.push_back(src.name);
                    }
                } else {
                    StagedPack sp;
                    sp.source     = src.name;
                    sp.uuid       = uuid;
                    sp.version    = mp.manifest.headerVersion.asString();
                    sp.name       = mp.manifest.name;
                    sp.stagedPath = dirPath;
                    for (auto const& d : mp.manifest.dependencies) {
                        sp.dependencies.push_back(d.isModule ? ("module:" + d.moduleName) : d.uuid);
                    }
                    uuidWinner[uuid] = res.packs.size();
                    res.packs.push_back(std::move(sp));
                    nextManaged[dir] = {src.name, f.size, f.mtime, f.count, uuid};
                    usedDirs.insert(dir);
                }
                reused = true;
                break;
            }
        }
        if (reused) continue;

        // Full import into a temp dir.
        fs::path tmpDir = opts.stageDir / (".tmp_ppo_" + std::to_string(myEnum));
        {
            std::string err;
            removeAllSafe(tmpDir, err);
        }
        fs::create_directories(tmpDir, ec);
        if (ec) {
            res.errors.emplace_back(src.name + ": cannot create temp dir: " + ec.message());
            continue;
        }
        bool        importOk = false;
        std::string failWhy;
        std::vector<std::string> packWarnings;

        auto fail = [&](std::string const& w) {
            failWhy = w;
            importOk = false;
        };

        if (src.isDir) {
            std::string err;
            if (!copyFolderPack(src.path, tmpDir, packWarnings, err)) {
                fail("folder copy failed: " + err);
            } else {
                importOk = true;
            }
        } else {
            // ---- archive path ----
            if (src.fp.size > opts.limits.maxArchiveBytes) {
                fail(
                    "archive too large (" + std::to_string(src.fp.size) + " > "
                    + std::to_string(opts.limits.maxArchiveBytes) + ")"
                );
            } else {
                std::FILE* zipFp = openFilePortable(src.path, "rb", L"rb");
                mz_zip_archive zip{};
                bool const zipOpened = (zipFp != nullptr) && (mz_zip_reader_init_cfile(&zip, zipFp, 0, 0) != 0);
                if (!zipOpened) {
                    if (zipFp) std::fclose(zipFp);
                    fail("not a readable zip archive");
                } else {
                    struct ZipGuard {
                        mz_zip_archive& z;
                        std::FILE*      fp;
                        ~ZipGuard() {
                            mz_zip_reader_end(&z);
                            if (fp) std::fclose(fp);
                        }
                    } zipGuard{zip, zipFp};

                    mz_uint num = mz_zip_reader_get_num_files(&zip);
                    if (num > opts.limits.maxEntries) {
                        fail("too many entries (" + std::to_string(num) + ")");
                    } else {
                        struct Entry {
                            mz_uint       index;
                            std::string   rel;
                            bool          isDir;
                            std::uint64_t comp, uncomp;
                        };
                        std::vector<Entry>       entries;
                        std::uint64_t            totalComp = 0, totalUncomp = 0;
                        bool                     scanOk = true;
                        mz_zip_archive_file_stat st{};
                        for (mz_uint i = 0; i < num && scanOk; ++i) {
                            if (!mz_zip_reader_file_stat(&zip, i, &st)) {
                                fail("cannot stat entry");
                                scanOk = false;
                                break;
                            }
                            std::string entryName  = st.m_filename;
                            bool        entryIsDir = st.m_is_directory != 0;
                            if (!entryIsDir && !entryName.empty() && entryName.back() == '/') {
                                entryIsDir = true;
                            }
                            if (isSymlinkMode(st.m_external_attr)) {
                                fail("symlink entry rejected: " + entryName);
                                scanOk = false;
                                break;
                            }
                            if (entryIsDir && entryName == "/") continue;
                            std::string rel, why;
                            if (!normalizeEntry(entryName, rel, why)) {
                                if (entryIsDir) continue; // tolerate odd dir entries
                                fail("unsafe entry '" + entryName + "' (" + why + ")");
                                scanOk = false;
                                break;
                            }
                            std::uint64_t comp   = static_cast<std::uint64_t>(st.m_comp_size);
                            std::uint64_t uncomp = static_cast<std::uint64_t>(st.m_uncomp_size);
                            if (!entryIsDir && comp == 0 && uncomp > 0) {
                                fail("suspicious zero compressed size in entry: " + rel);
                                scanOk = false;
                                break;
                            }
                            if (uncomp > opts.limits.maxEntryBytes) {
                                fail("entry too large: " + rel);
                                scanOk = false;
                                break;
                            }
                            if (comp > 0 && uncomp / comp > opts.limits.maxCompressionRatio) {
                                fail("suspicious compression ratio in entry: " + rel);
                                scanOk = false;
                                break;
                            }
                            if (uncomp > opts.limits.maxUncompressedBytes - totalUncomp) {
                                fail("total uncompressed size exceeds limit");
                                scanOk = false;
                                break;
                            }
                            totalComp += comp;
                            totalUncomp += uncomp;
                            entries.push_back({i, rel, entryIsDir, comp, uncomp});
                        }
                        if (scanOk && totalComp > 0
                            && totalUncomp / totalComp > opts.limits.maxCompressionRatio) {
                            fail("suspicious total compression ratio");
                            scanOk = false;
                        }
                        // Root manifests retain precedence (some packs contain
                        // nested manifests as data). Otherwise require exactly
                        // one candidate, at any depth, to avoid choosing a pack
                        // arbitrarily from a multi-pack archive.
                        std::string prefix;
                        if (scanOk) {
                            bool hasRoot = false;
                            std::vector<std::string> manifests;
                            for (auto const& e : entries) {
                                if (e.isDir) continue;
                                if (e.rel == "manifest.json") hasRoot = true;
                                auto const slash = e.rel.rfind('/');
                                if (slash != std::string::npos && e.rel.substr(slash + 1) == "manifest.json")
                                    manifests.push_back(e.rel);
                            }
                            // Preserve the legacy one-wrapper layout even if
                            // that pack itself contains deeper manifests.
                            std::set<std::string> topFolders;
                            for (auto const& e : entries) {
                                auto const slash = e.rel.find('/');
                                if (slash != std::string::npos) topFolders.insert(e.rel.substr(0, slash));
                            }
                            std::string legacyManifest;
                            if (topFolders.size() == 1) {
                                std::string const candidate = *topFolders.begin() + "/manifest.json";
                                for (auto const& name : manifests) {
                                    if (name == candidate) legacyManifest = name;
                                }
                            }
                            if (!hasRoot && (!legacyManifest.empty() || manifests.size() == 1)) {
                                std::string const& selected = legacyManifest.empty() ? manifests.front() : legacyManifest;
                                prefix = selected.substr(0, selected.rfind('/') + 1);
                                std::size_t outside = 0;
                                for (auto const& e : entries) {
                                    if (!e.isDir && e.rel.compare(0, prefix.size(), prefix) != 0) ++outside;
                                }
                                if (outside) {
                                    std::string warning = "ignored " + std::to_string(outside)
                                                        + " file(s) outside the pack folder";
                                    packWarnings.push_back(warning);
                                    res.warnings.push_back(src.name + ": " + warning);
                                }
                            } else if (!hasRoot) {
                                fail(manifests.empty() ? "manifest.json not found" : "multiple nested manifest.json files; split the archive into individual packs");
                                scanOk = false;
                            }
                        }
                        // Extract with collision + escape + streaming byte-limit checks.
                        std::set<std::string> madeDirs, madeFiles;
                        std::uint64_t         writtenTotal = 0;
                        if (scanOk) {
                            for (auto const& e : entries) {
                                std::string rel = e.rel;
                                if (!prefix.empty()) {
                                    if (rel.size() <= prefix.size()
                                        || rel.compare(0, prefix.size(), prefix) != 0) {
                                        continue; // validated above; outside the selected pack folder
                                    }
                                    rel = rel.substr(prefix.size());
                                    if (rel.empty()) continue;
                                }
                                fs::path relPath = utf8ToPath(rel);
                                if (relPath.empty() || relPath.is_absolute()) {
                                    fail("unsafe entry path: " + e.rel);
                                    scanOk = false;
                                    break;
                                }
                                fs::path target = tmpDir / relPath;
                                if (!pathInside(tmpDir, target)) {
                                    fail("entry escapes target dir: " + e.rel);
                                    scanOk = false;
                                    break;
                                }
                                std::string key = lowerStr(rel);
                                if (e.isDir) {
                                    if (madeFiles.count(key)) {
                                        fail("file/directory name collision: " + rel);
                                        scanOk = false;
                                        break;
                                    }
                                    madeDirs.insert(key);
                                    fs::create_directories(target, ec);
                                    if (ec) {
                                        fail("cannot create dir: " + rel);
                                        scanOk = false;
                                        break;
                                    }
                                } else {
                                    if (madeDirs.count(key) || madeFiles.count(key)) {
                                        fail("file/directory name collision: " + rel);
                                        scanOk = false;
                                        break;
                                    }
                                    madeFiles.insert(key);
                                    fs::create_directories(target.parent_path(), ec);
                                    if (ec) {
                                        fail("cannot create parent dir: " + rel);
                                        scanOk = false;
                                        break;
                                    }
                                    std::FILE* outFp = openFilePortable(target, "wb", L"wb");
                                    if (!outFp) {
                                        fail("cannot create output file: " + rel);
                                        scanOk = false;
                                        break;
                                    }
                                    StreamExtractCtx sctx;
                                    sctx.fp            = outFp;
                                    sctx.entryWritten  = 0;
                                    sctx.totalWritten  = writtenTotal;
                                    sctx.maxEntryBytes = opts.limits.maxEntryBytes;
                                    sctx.maxTotalBytes = opts.limits.maxUncompressedBytes;

                                    mz_bool const okExtract = mz_zip_reader_extract_to_callback(
                                        &zip, e.index, &streamExtractWriteCallback, &sctx, 0
                                    );
                                    int const closeRes = std::fclose(outFp);
                                    if (sctx.limitExceeded) {
                                        std::error_code rmEc;
                                        fs::remove(target, rmEc);
                                        fail("extracted size exceeds limit: " + rel);
                                        scanOk = false;
                                        break;
                                    }
                                    if (!okExtract || sctx.ioError || closeRes != 0) {
                                        std::error_code rmEc;
                                        fs::remove(target, rmEc);
                                        fail("extract failed: " + rel);
                                        scanOk = false;
                                        break;
                                    }
                                    writtenTotal = sctx.totalWritten;
                                    if (sctx.entryWritten != e.uncomp) {
                                        packWarnings.emplace_back(
                                            "entry size differs from header (" + rel + "), kept anyway"
                                        );
                                    }
                                }
                            }
                        }
                        if (scanOk) importOk = true;
                    }
                }
            }
        }

        ManifestParseResult mp;
        if (importOk) {
            bool        ok  = false;
            std::string txt = readFileText(tmpDir / "manifest.json", ok);
            if (!ok) {
                fail("manifest.json missing after import");
                importOk = false;
            } else {
                mp = parseManifest(txt);
                if (!mp.ok) {
                    for (auto const& e : mp.errors) fail(e);
                    importOk = false;
                }
            }
        }

        if (!importOk) {
            res.errors.emplace_back(src.name + ": " + failWhy);
            std::string err;
            removeAllSafe(tmpDir, err);
            continue;
        }
        for (auto const& w : mp.warnings) packWarnings.emplace_back(src.name + ": " + w);

        std::string uuid = mp.manifest.headerUuid;
        // Duplicate UUID resolution by priority rank.
        auto        wit = uuidWinner.find(uuid);
        std::string WinnerNote;
        if (wit != uuidWinner.end()) {
            StagedPack& win = res.packs[wit->second];
            if (rankOf(src.name, myEnum) < rankOf(win.source, 0)) {
                res.warnings.emplace_back(
                    src.name + ": duplicate UUID " + uuid + ", replaces lower-priority " + win.source
                );
                // Remove the previously staged winner (unless an in-world
                // rescan asked to keep staged dirs: the old dir stays on
                // disk and keeps its managed entry; the replacement is
                // staged under a fresh name below).
                std::string const oldDir = pathToUtf8(win.stagedPath.filename());
                if (opts.keepRemoved) {
                    res.warnings.emplace_back(
                        "in-world rescan: keeping replaced dir " + oldDir
                        + " on disk, cleanup deferred to next startup"
                    );
                } else {
                    std::string err;
                    removeAllSafe(win.stagedPath, err);
                    usedDirs.erase(oldDir);
                    for (auto itn = nextManaged.begin(); itn != nextManaged.end();) {
                        if (itn->second.uuid == uuid) itn = nextManaged.erase(itn);
                        else
                            ++itn;
                    }
                }
                win.aliases.push_back(win.source);
                // Fall through to stage this one; aliases preserved below.
                WinnerNote = win.aliases.empty() ? "" : win.aliases.front();
                // Mark replaced: keep alias list.
                StagedPack replacement;
                replacement.aliases = win.aliases;
                win                 = std::move(replacement); // placeholder, filled below
            } else {
                res.warnings.emplace_back(
                    src.name + ": duplicate UUID " + uuid + ", skipped (lower priority than " + win.source
                    + ")"
                );
                win.aliases.push_back(src.name);
                std::string err;
                removeAllSafe(tmpDir, err);
                continue;
            }
        }

        std::string want = stagedDirName(mp.manifest.name.empty() ? src.name : mp.manifest.name, uuid);
        std::string dir  = uniqueStagedName(want, uuid);
        fs::path    dest = opts.stageDir / utf8ToPath(dir);
        // Remove same-name stale target (only if managed or temp-like).
        if (fs::exists(dest, ec)) {
            if (managed.count(dir)) {
                if (opts.keepRemoved) {
                    // In-world rescan: never delete the old staged dir.
                    // Keep its managed entry and stage under a fresh name.
                    res.warnings.emplace_back(
                        "in-world rescan: keeping replaced dir " + dir
                        + " on disk, cleanup deferred to next startup"
                    );
                    nextManaged[dir] = managed[dir];
                    int n            = 2;
                    do {
                        dir  = want + "_r" + std::to_string(n++);
                        dest = opts.stageDir / utf8ToPath(dir);
                    } while (fs::exists(dest, ec) || usedDirs.count(dir));
                } else {
                    std::string err;
                    removeAllSafe(dest, err);
                }
            } else {
                dir  = uniqueStagedName(want + "_ppo", uuid);
                dest = opts.stageDir / utf8ToPath(dir);
            }
        }
        fs::rename(tmpDir, dest, ec);
        if (ec) {
            res.errors.emplace_back(src.name + ": cannot stage directory: " + ec.message());
            std::string err;
            removeAllSafe(tmpDir, err);
            continue;
        }

        StagedPack sp;
        sp.source     = src.name;
        sp.uuid       = uuid;
        sp.version    = mp.manifest.headerVersion.asString();
        sp.name       = mp.manifest.name;
        sp.stagedPath = dest;
        sp.warnings   = packWarnings;
        for (auto const& d : mp.manifest.dependencies) {
            if (d.isModule) sp.dependencies.push_back("module:" + d.moduleName + "@" + toPackVersionStr(d.version));
            else
                sp.dependencies.push_back(d.uuid + "@" + toPackVersionStr(d.version));
        }
        auto itw = uuidWinner.find(uuid);
        if (itw != uuidWinner.end()) {
            // Replacement path: preserve aliases accumulated above.
            sp.aliases             = res.packs[itw->second].aliases;
            res.packs[itw->second] = std::move(sp);
        } else {
            uuidWinner[uuid] = res.packs.size();
            res.packs.push_back(std::move(sp));
        }
        Fingerprint const& f = src.fp;
        nextManaged[dir]     = {src.name, f.size, f.mtime, f.count, uuid};
        usedDirs.insert(dir);
        (void)WinnerNote;
    }

    // Stale cleanup: only dirs listed in the previous managed file. An
    // in-world rescan defers deletions to the next startup (keeps entries).
    for (auto const& [dir, e] : managed) {
        if (!usedDirs.count(dir)) {
            if (opts.keepRemoved) {
                res.warnings.emplace_back(
                    "in-world rescan: keeping removed dir " + dir
                    + " on disk, cleanup deferred to next startup"
                );
                nextManaged[dir] = e;
                continue;
            }
            std::string err;
            if (!removeAllSafe(opts.stageDir / utf8ToPath(dir), err)) {
                res.warnings.emplace_back("stale cleanup " + dir + " failed: " + err);
                nextManaged[dir] = e;
            }
        }
    }
    // Leftover temp dirs.
    {
        fs::directory_iterator it(opts.stageDir, ec);
        if (!ec) {
            for (auto const& de : it) {
                std::string n = pathToUtf8(de.path().filename());
                if (n.rfind(".tmp_ppo_", 0) == 0) {
                    std::string err;
                    removeAllSafe(de.path(), err);
                }
            }
        }
    }

    std::string err;
    if (!saveManaged(opts.stageDir, nextManaged, err)) res.errors.emplace_back(err);
    return res;
    } catch (std::exception const& e) {
        res.errors.emplace_back(std::string("import internal error: ") + e.what());
        return res;
    } catch (...) {
        res.errors.emplace_back("import internal error: unknown exception");
        return res;
    }
}

// Helper defined after use point (declared here to keep diff small).
std::string toPackVersionStr(std::vector<int> const& v) {
    std::string s;
    for (size_t i = 0; i < 3; ++i) {
        if (i) s += '.';
        s += std::to_string(i < v.size() ? v[i] : 0);
    }
    return s;
}

} // namespace ppo
