// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// seedhome copy (seed_home.h)

#include <cstdio>
#include <vector>
#include <dirent.h>
#include <sys/stat.h>
#include "azahar_wiiu/battery/seed_home.h"

namespace Battery::SeedHome {

namespace {
constexpr int kMaxDepth = 32;
constexpr std::size_t kBufferSize = 256 * 1024;

bool Fail(Stats& stats, const char* what, const std::string& path) {
    stats.error = std::string(what) + " " + path;
    return false;
}

bool IsDir(const std::string& path) {
    struct stat st;
    return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool MakeDir(const std::string& path, Stats& stats) {
    if (IsDir(path))
        return true;
    if (::mkdir(path.c_str(), 0777) != 0 && !IsDir(path))
        return Fail(stats, "mkdir", path);
    stats.dirs++;
    return true;
}

bool CopyFile(const std::string& src, const std::string& dst, std::vector<char>& buf,
              Stats& stats) {
    std::FILE* in = std::fopen(src.c_str(), "rb");
    if (!in)
        return Fail(stats, "open", src);
    std::FILE* out = std::fopen(dst.c_str(), "wb");
    if (!out) {
        std::fclose(in);
        return Fail(stats, "create", dst);
    }
    bool ok = true;
    std::size_t n;
    while ((n = std::fread(buf.data(), 1, buf.size(), in)) > 0) {
        if (std::fwrite(buf.data(), 1, n, out) != n) {
            ok = Fail(stats, "write", dst);
            break;
        }
        stats.bytes += n;
    }
    if (ok && std::ferror(in))
        ok = Fail(stats, "read", src);
    std::fclose(in);
    if (std::fclose(out) != 0 && ok)
        ok = Fail(stats, "close", dst);
    if (ok)
        stats.files++;
    return ok;
}

bool CopyDir(const std::string& src, const std::string& dst, int depth, std::vector<char>& buf,
             Stats& stats) {
    if (depth > kMaxDepth)
        return Fail(stats, "too deep", src);
    if (!MakeDir(dst, stats))
        return false;
    DIR* d = ::opendir(src.c_str());
    if (!d)
        return Fail(stats, "opendir", src);
    // Names first, then copy: no directory handle stays open while recursing
    std::vector<std::string> names;
    while (const dirent* e = ::readdir(d)) {
        const std::string name = e->d_name;
        if (name != "." && name != "..")
            names.push_back(name);
    }
    ::closedir(d);
    for (const std::string& name : names) {
        const std::string from = src + "/" + name, to = dst + "/" + name;
        struct stat st;
        if (::stat(from.c_str(), &st) != 0)
            return Fail(stats, "stat", from);
        const bool ok = S_ISDIR(st.st_mode) ? CopyDir(from, to, depth + 1, buf, stats)
                                            : CopyFile(from, to, buf, stats);
        if (!ok)
            return false;
    }
    return true;
}
} // namespace

bool CopyTree(const std::string& src, const std::string& dst, Stats& stats) {
    if (!IsDir(src)) {
        stats.skipped++;
        return true;
    }
    if (dst == src || dst.rfind(src + "/", 0) == 0)
        return Fail(stats, "destination inside source", dst);
    std::vector<char> buf(kBufferSize);
    return CopyDir(src, dst, 0, buf, stats);
}

bool Seed(const std::string& home, const std::string& run_dir, Stats& stats) {
    for (const char* dir : kDirs) {
        if (!CopyTree(home + dir, run_dir + dir, stats))
            return false;
    }
    return true;
}

} // namespace Battery::SeedHome
