// gow3 (Switch): the recompiler's dump paths (IsDumpShaders, always off here) still reference
// these; files are never opened.
#include "common/io_file.h"
#include "common/path_util.h"

namespace Common::FS {

IOFile::IOFile(const std::filesystem::path& path, FileAccessMode mode, FileType type, FileShareFlag flag) {
    (void)path;
    (void)mode;
    (void)type;
    (void)flag;
}

IOFile::~IOFile() = default;

const std::filesystem::path& GetUserPath(PathType user_path) {
    (void)user_path;
    static const std::filesystem::path path{"sdmc:/switch/gow3"};
    return path;
}

} // namespace Common::FS
