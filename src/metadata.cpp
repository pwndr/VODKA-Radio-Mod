#include "metadata.hpp"
#include "utf8_path.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <fstream>

namespace vradio {

namespace {

constexpr size_t kMaxMetadataReadBytes = 8 * 1024 * 1024; // 8 MiB safety cap
constexpr size_t kMaxCoverBytes = 4 * 1024 * 1024;        // 4 MiB cover art cap

uint32_t read_be32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint32_t read_be24(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 16) |
           (static_cast<uint32_t>(p[1]) << 8) |
           static_cast<uint32_t>(p[2]);
}

uint32_t read_le32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint32_t read_synchsafe32(const uint8_t* p) noexcept {
    return ((static_cast<uint32_t>(p[0] & 0x7F)) << 21) |
           ((static_cast<uint32_t>(p[1] & 0x7F)) << 14) |
           ((static_cast<uint32_t>(p[2] & 0x7F)) << 7) |
           static_cast<uint32_t>(p[3] & 0x7F);
}

std::string trim_nul_and_space(std::string s) {
    while (!s.empty() && (s.back() == '\0' || std::isspace(static_cast<unsigned char>(s.back())))) {
        s.pop_back();
    }
    size_t b = 0;
    while (b < s.size() && (s[b] == '\0' || std::isspace(static_cast<unsigned char>(s[b])))) {
        ++b;
    }
    return s.substr(b);
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp == 0) return;
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string decode_id3_text(uint8_t encoding, const uint8_t* ptr, size_t len) {
    if (!ptr || len == 0) return {};
    std::string out;
    if (encoding == 0) { // ISO-8859-1
        out.reserve(len);
        for (size_t i = 0; i < len && ptr[i] != 0; ++i) {
            append_utf8(out, ptr[i]);
        }
        return trim_nul_and_space(out);
    }
    if (encoding == 3) { // UTF-8
        size_t n = 0;
        while (n < len && ptr[n] != 0) ++n;
        return trim_nul_and_space(std::string(reinterpret_cast<const char*>(ptr), n));
    }
    if (encoding == 1 || encoding == 2) { // UTF-16 with BOM or UTF-16BE
        bool big_endian = (encoding == 2);
        size_t pos = 0;
        if (encoding == 1 && len >= 2) {
            if (ptr[0] == 0xFE && ptr[1] == 0xFF) {
                big_endian = true;
                pos = 2;
            } else if (ptr[0] == 0xFF && ptr[1] == 0xFE) {
                big_endian = false;
                pos = 2;
            }
        }
        while (pos + 1 < len) {
            uint16_t u = big_endian
                             ? static_cast<uint16_t>((ptr[pos] << 8) | ptr[pos + 1])
                             : static_cast<uint16_t>(ptr[pos] | (ptr[pos + 1] << 8));
            pos += 2;
            if (u == 0) break;
            if (u >= 0xD800 && u <= 0xDBFF && pos + 1 < len) {
                uint16_t low = big_endian
                                   ? static_cast<uint16_t>((ptr[pos] << 8) | ptr[pos + 1])
                                   : static_cast<uint16_t>(ptr[pos] | (ptr[pos + 1] << 8));
                if (low >= 0xDC00 && low <= 0xDFFF) {
                    pos += 2;
                    uint32_t cp = 0x10000 + ((static_cast<uint32_t>(u - 0xD800) << 10) |
                                             static_cast<uint32_t>(low - 0xDC00));
                    append_utf8(out, cp);
                    continue;
                }
            }
            append_utf8(out, u);
        }
        return trim_nul_and_space(out);
    }
    return {};
}

std::vector<uint8_t> remove_unsync(const uint8_t* ptr, size_t len) {
    std::vector<uint8_t> out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(ptr[i]);
        if (ptr[i] == 0xFF && i + 1 < len && ptr[i + 1] == 0x00) {
            ++i;
        }
    }
    return out;
}

void apply_vorbis_comment_kv(const std::string& kv, TrackMetadata& out) {
    const size_t eq = kv.find('=');
    if (eq == std::string::npos) return;
    std::string key = kv.substr(0, eq);
    for (char& c : key) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    const std::string val = trim_nul_and_space(kv.substr(eq + 1));
    if (val.empty()) return;

    if (key == "TITLE" && out.title.empty()) {
        out.title = val;
    } else if ((key == "ARTIST" || key == "ALBUMARTIST") && out.artist.empty()) {
        out.artist = val;
    } else if (key == "ALBUM" && out.album.empty()) {
        out.album = val;
    } else if (key == "METADATA_BLOCK_PICTURE" && out.cover_bytes.empty()) {
        const auto decoded = base64_decode(val);
        if (!decoded.empty()) {
            parse_flac_picture_block(decoded.data(), decoded.size(), out.cover_bytes, out.cover_mime);
        }
    }
}

bool parse_vorbis_comment_block(const uint8_t* ptr, size_t len, TrackMetadata& out) {
    if (!ptr || len < 8) return false;
    size_t pos = 0;
    const uint32_t vendor_len = read_le32(ptr + pos);
    pos += 4;
    if (vendor_len > len - pos) return false;
    pos += vendor_len;
    if (len - pos < 4) return false;
    const uint32_t count = read_le32(ptr + pos);
    pos += 4;
    const uint32_t capped = std::min<uint32_t>(count, 1024);
    bool any = false;
    for (uint32_t i = 0; i < capped; ++i) {
        if (len - pos < 4) break;
        const uint32_t slen = read_le32(ptr + pos);
        pos += 4;
        if (slen > len - pos) break;
        std::string kv(reinterpret_cast<const char*>(ptr + pos), slen);
        pos += slen;
        apply_vorbis_comment_kv(kv, out);
        any = true;
    }
    return any;
}

std::vector<uint8_t> read_file_prefix(const std::filesystem::path& p, size_t max_bytes) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return {};
    ifs.seekg(0, std::ios::end);
    const std::streamoff sz = ifs.tellg();
    if (sz <= 0) return {};
    const size_t n = std::min<size_t>(static_cast<size_t>(sz), max_bytes);
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> buf(n);
    ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(n));
    buf.resize(static_cast<size_t>(ifs.gcount()));
    return buf;
}

void fill_fallback_from_filename(const std::filesystem::path& p, TrackMetadata& out) {
    if (!out.title.empty()) return;
    std::string stem = path_to_utf8(p.stem());
    // Common pattern: "Artist - Title" or "01 - Artist - Title"
    const size_t dash = stem.find(" - ");
    if (dash != std::string::npos) {
        std::string left = trim_nul_and_space(stem.substr(0, dash));
        std::string right = trim_nul_and_space(stem.substr(dash + 3));
        // If left looks like a track number ("01"), split right again if possible.
        bool all_digits = !left.empty() && std::all_of(left.begin(), left.end(), [](unsigned char c) {
                              return std::isdigit(c) != 0;
                          });
        if (all_digits) {
            const size_t dash2 = right.find(" - ");
            if (dash2 != std::string::npos) {
                if (out.artist.empty()) out.artist = trim_nul_and_space(right.substr(0, dash2));
                out.title = trim_nul_and_space(right.substr(dash2 + 3));
                return;
            }
            out.title = right;
            return;
        }
        if (out.artist.empty()) out.artist = left;
        out.title = right;
        return;
    }
    out.title = stem.empty() ? "Unknown Track" : stem;
}

} // namespace

std::vector<uint8_t> base64_decode(const std::string& input) {
    static constexpr std::array<int8_t, 256> kTable = []() {
        std::array<int8_t, 256> t{};
        t.fill(-1);
        for (int i = 0; i < 26; ++i) {
            t[static_cast<size_t>('A' + i)] = static_cast<int8_t>(i);
            t[static_cast<size_t>('a' + i)] = static_cast<int8_t>(26 + i);
        }
        for (int i = 0; i < 10; ++i) {
            t[static_cast<size_t>('0' + i)] = static_cast<int8_t>(52 + i);
        }
        t[static_cast<size_t>('+')] = 62;
        t[static_cast<size_t>('/')] = 63;
        return t;
    }();

    std::vector<uint8_t> out;
    out.reserve((input.size() * 3) / 4);
    uint32_t val = 0;
    int bits = -8;
    for (unsigned char c : input) {
        if (c == '=') break;
        const int8_t d = kTable[c];
        if (d < 0) continue;
        val = (val << 6) | static_cast<uint32_t>(d);
        bits += 6;
        if (bits >= 0) {
            out.push_back(static_cast<uint8_t>((val >> bits) & 0xFF));
            bits -= 8;
            if (out.size() > kMaxCoverBytes + 1024) return {};
        }
    }
    return out;
}

bool parse_flac_picture_block(const uint8_t* ptr, size_t len,
                              std::vector<uint8_t>& out_bytes,
                              std::string& out_mime) {
    if (!ptr || len < 32) return false;
    size_t pos = 0;
    pos += 4; // picture_type
    const uint32_t mime_len = read_be32(ptr + pos);
    pos += 4;
    if (mime_len > len - pos) return false;
    std::string mime(reinterpret_cast<const char*>(ptr + pos), mime_len);
    pos += mime_len;
    if (len - pos < 4) return false;
    const uint32_t desc_len = read_be32(ptr + pos);
    pos += 4;
    if (desc_len > len - pos) return false;
    pos += desc_len;
    if (len - pos < 20) return false; // width, height, depth, colors, data_len
    pos += 16;
    const uint32_t data_len = read_be32(ptr + pos);
    pos += 4;
    if (data_len == 0 || data_len > kMaxCoverBytes || data_len > len - pos) return false;
    out_mime = std::move(mime);
    out_bytes.assign(ptr + pos, ptr + pos + data_len);
    return true;
}

bool parse_id3v2_metadata(const std::vector<uint8_t>& data, TrackMetadata& out) {
    if (data.size() < 10) return false;
    if (data[0] != 'I' || data[1] != 'D' || data[2] != '3') return false;
    const uint8_t version = data[3];
    if (version != 3 && version != 4) return false;
    const uint8_t flags = data[5];
    const bool global_unsync = (flags & 0x80) != 0;
    const bool has_ext_header = (flags & 0x40) != 0;
    const uint32_t tag_size = read_synchsafe32(data.data() + 6);
    if (tag_size == 0) return false;

    const size_t raw_end = std::min<size_t>(data.size(), static_cast<size_t>(10) + tag_size);
    std::vector<uint8_t> body;
    const uint8_t* p = data.data() + 10;
    size_t body_len = raw_end - 10;
    if (global_unsync && version == 3) {
        body = remove_unsync(p, body_len);
        p = body.data();
        body_len = body.size();
    }

    size_t pos = 0;
    if (has_ext_header) {
        if (body_len < 4) return false;
        const uint32_t ext_sz = (version == 4) ? read_synchsafe32(p) : (read_be32(p) + 4);
        if (ext_sz > body_len) return false;
        pos += ext_sz;
    }

    bool found_any = false;
    while (pos + 10 <= body_len) {
        if (p[pos] == 0) break; // Padding
        std::string frame_id(reinterpret_cast<const char*>(p + pos), 4);
        const uint32_t frame_sz = (version == 4) ? read_synchsafe32(p + pos + 4) : read_be32(p + pos + 4);
        const uint16_t frame_flags = static_cast<uint16_t>((p[pos + 8] << 8) | p[pos + 9]);
        pos += 10;
        if (frame_sz == 0 || frame_sz > body_len - pos) break;

        const uint8_t* fptr = p + pos;
        size_t flen = frame_sz;
        pos += frame_sz;

        std::vector<uint8_t> frame_tmp;
        const bool frame_unsync = (version == 4) && ((frame_flags & 0x0002) != 0);
        const bool has_dli = (version == 4) && ((frame_flags & 0x0001) != 0);
        if (has_dli) {
            if (flen < 4) continue;
            fptr += 4;
            flen -= 4;
        }
        if (frame_unsync) {
            frame_tmp = remove_unsync(fptr, flen);
            fptr = frame_tmp.data();
            flen = frame_tmp.size();
        }

        if (frame_id == "TIT2" && flen >= 2 && out.title.empty()) {
            out.title = decode_id3_text(fptr[0], fptr + 1, flen - 1);
            found_any = true;
        } else if ((frame_id == "TPE1" || frame_id == "TPE2") && flen >= 2 && out.artist.empty()) {
            out.artist = decode_id3_text(fptr[0], fptr + 1, flen - 1);
            found_any = true;
        } else if (frame_id == "TALB" && flen >= 2 && out.album.empty()) {
            out.album = decode_id3_text(fptr[0], fptr + 1, flen - 1);
            found_any = true;
        } else if (frame_id == "APIC" && flen >= 6 && out.cover_bytes.empty()) {
            const uint8_t enc = fptr[0];
            size_t idx = 1;
            size_t mime_start = idx;
            while (idx < flen && fptr[idx] != 0) ++idx;
            if (idx >= flen) continue;
            std::string mime(reinterpret_cast<const char*>(fptr + mime_start), idx - mime_start);
            ++idx; // NUL after mime
            if (idx >= flen) continue;
            ++idx; // picture type byte
            // Skip NUL-terminated description (1 byte NUL for enc 0/3, 2-byte NUL for UTF-16 enc 1/2)
            if (enc == 1 || enc == 2) {
                while (idx + 1 < flen && !(fptr[idx] == 0 && fptr[idx + 1] == 0)) idx += 2;
                idx = std::min(flen, idx + 2);
            } else {
                while (idx < flen && fptr[idx] != 0) ++idx;
                idx = std::min(flen, idx + 1);
            }
            if (idx < flen) {
                const size_t img_len = flen - idx;
                if (img_len > 0 && img_len <= kMaxCoverBytes) {
                    out.cover_mime = std::move(mime);
                    out.cover_bytes.assign(fptr + idx, fptr + flen);
                    found_any = true;
                }
            }
        }
    }
    return found_any;
}

bool parse_flac_metadata(const std::vector<uint8_t>& data, TrackMetadata& out) {
    if (data.size() < 8) return false;
    if (std::memcmp(data.data(), "fLaC", 4) != 0) return false;
    size_t pos = 4;
    bool found_any = false;
    while (pos + 4 <= data.size()) {
        const uint8_t hdr = data[pos];
        const bool is_last = (hdr & 0x80) != 0;
        const uint8_t block_type = hdr & 0x7F;
        const uint32_t block_len = read_be24(data.data() + pos + 1);
        pos += 4;
        if (block_len > data.size() - pos) break;

        if (block_type == 4) { // VORBIS_COMMENT
            if (parse_vorbis_comment_block(data.data() + pos, block_len, out)) {
                found_any = true;
            }
        } else if (block_type == 6 && out.cover_bytes.empty()) { // PICTURE
            if (parse_flac_picture_block(data.data() + pos, block_len, out.cover_bytes, out.cover_mime)) {
                found_any = true;
            }
        }
        pos += block_len;
        if (is_last) break;
    }
    return found_any;
}

bool parse_ogg_metadata(const std::vector<uint8_t>& data, TrackMetadata& out) {
    if (data.size() < 27 || std::memcmp(data.data(), "OggS", 4) != 0) return false;

    // Reassemble first few Ogg packets (sufficient for Vorbis comment header / OpusTags)
    std::vector<uint8_t> current_packet;
    size_t pos = 0;
    int pages = 0;
    while (pos + 27 <= data.size() && pages < 32) {
        if (std::memcmp(data.data() + pos, "OggS", 4) != 0) break;
        const uint8_t seg_count = data[pos + 26];
        if (pos + 27 + seg_count > data.size()) break;
        const uint8_t* seg_table = data.data() + pos + 27;
        size_t payload_pos = pos + 27 + seg_count;
        size_t payload_total = 0;
        for (size_t i = 0; i < seg_count; ++i) payload_total += seg_table[i];
        if (payload_pos + payload_total > data.size()) break;

        size_t seg_off = payload_pos;
        for (size_t i = 0; i < seg_count; ++i) {
            const uint8_t slen = seg_table[i];
            if (current_packet.size() + slen <= kMaxMetadataReadBytes) {
                current_packet.insert(current_packet.end(), data.data() + seg_off, data.data() + seg_off + slen);
            }
            seg_off += slen;
            if (slen < 255) {
                // Packet complete
                if (current_packet.size() > 8 &&
                    std::memcmp(current_packet.data(), "OpusTags", 8) == 0) {
                    return parse_vorbis_comment_block(current_packet.data() + 8,
                                                      current_packet.size() - 8,
                                                      out);
                }
                if (current_packet.size() > 7 &&
                    current_packet[0] == 0x03 &&
                    std::memcmp(current_packet.data() + 1, "vorbis", 6) == 0) {
                    return parse_vorbis_comment_block(current_packet.data() + 7,
                                                      current_packet.size() - 7,
                                                      out);
                }
                current_packet.clear();
            }
        }
        pos = payload_pos + payload_total;
        ++pages;
    }
    return false;
}

std::filesystem::path find_folder_cover(const std::filesystem::path& dir) {
    static constexpr std::array<const char*, 8> kCandidates = {
        "cover.png", "cover.jpg", "cover.jpeg",
        "station.png", "station.jpg",
        "folder.png", "folder.jpg", "folder.jpeg"
    };
    std::error_code ec;
    for (const char* name : kCandidates) {
        auto p = dir / name;
        if (std::filesystem::is_regular_file(p, ec)) {
            return p;
        }
    }
    return {};
}

TrackMetadata read_track_metadata(const std::filesystem::path& audio_path,
                                  const std::filesystem::path& station_cover_path) {
    TrackMetadata meta;
    const auto prefix = read_file_prefix(audio_path, kMaxMetadataReadBytes);
    if (!prefix.empty()) {
        if (!parse_id3v2_metadata(prefix, meta)) {
            if (!parse_flac_metadata(prefix, meta)) {
                parse_ogg_metadata(prefix, meta);
            }
        }
    }

    if (meta.cover_bytes.empty()) {
        std::filesystem::path cover = station_cover_path;
        if (cover.empty()) {
            cover = find_folder_cover(audio_path.parent_path());
        }
        if (!cover.empty()) {
            meta.cover_bytes = read_file_prefix(cover, kMaxCoverBytes);
            if (!meta.cover_bytes.empty()) {
                std::string ext = path_to_utf8(cover.extension());
                for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                meta.cover_mime = (ext == ".png") ? "image/png" : "image/jpeg";
            }
        }
    }

    fill_fallback_from_filename(audio_path, meta);
    if (meta.artist.empty()) {
        meta.artist = "Custom Radio";
    }
    return meta;
}

} // namespace vradio
