// Reading a ZIP archive that is held in memory.
#pragma once
#include <algorithm>
#include <cstring>
#include <memory>
#include <string_view>

#include <unzip.h>

namespace ghn {

struct ZipBytes {
    std::string_view body;
    size_t offset = 0;
};

inline voidpf ZCALLBACK open_bytes(voidpf opaque, const void*, int mode) {
    if ((mode & ZLIB_FILEFUNC_MODE_READWRITEFILTER) != ZLIB_FILEFUNC_MODE_READ) return nullptr;
    static_cast<ZipBytes*>(opaque)->offset = 0;
    return opaque;
}

inline uLong ZCALLBACK read_bytes(voidpf, voidpf stream, void* output, uLong size) {
    auto& input = *static_cast<ZipBytes*>(stream);
    size_t length = std::min<size_t>(size, input.body.size() - input.offset);
    if (length) std::memcpy(output, input.body.data() + input.offset, length);
    input.offset += length;
    return static_cast<uLong>(length);
}

inline uLong ZCALLBACK write_bytes(voidpf, voidpf, const void*, uLong) { return 0; }
inline int ZCALLBACK close_bytes(voidpf, voidpf) { return 0; }
inline int ZCALLBACK error_bytes(voidpf, voidpf) { return 0; }

inline ZPOS64_T ZCALLBACK tell_bytes(voidpf, voidpf stream) {
    return static_cast<ZipBytes*>(stream)->offset;
}

inline long ZCALLBACK seek_bytes(voidpf, voidpf stream, ZPOS64_T offset, int origin) {
    auto& input = *static_cast<ZipBytes*>(stream);
    size_t base = 0;
    if (origin == ZLIB_FILEFUNC_SEEK_CUR) base = input.offset;
    else if (origin == ZLIB_FILEFUNC_SEEK_END) base = input.body.size();
    else if (origin != ZLIB_FILEFUNC_SEEK_SET) return -1;
    if (offset > input.body.size() - base) return -1;
    input.offset = base + static_cast<size_t>(offset);
    return 0;
}

using ZipFile = std::unique_ptr<void, decltype(&unzClose)>;
inline ZipFile open_zip(ZipBytes& input) {  // null when it is no archive; `input` outlives it
    zlib_filefunc64_def callbacks{open_bytes, read_bytes, write_bytes, tell_bytes, seek_bytes, close_bytes, error_bytes, &input};
    return ZipFile(unzOpen2_64(&input, &callbacks), unzClose);
}

// Where the system's minizip is minizip-ng, it writes longer records than the classic header declares.
template <class Record>
struct Roomy : Record {
    char room[64]{};
};
using ZipInfo = Roomy<unz_global_info64>;
using ZipEntry = Roomy<unz_file_info64>;

}  // namespace ghn
