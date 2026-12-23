#include "file_util.h"
#include "platform.h"

namespace FileUtil {

bool AtomicWriteBinary(const std::string& path, const void* data, size_t len) {
    return Platform().AtomicWriteBinary(path, data, len);
}

bool AtomicWriteText(const std::string& path, const std::string& content) {
    return Platform().AtomicWriteText(path, content);
}

} // namespace FileUtil
