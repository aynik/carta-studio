#pragma once

/**
 * @file AudioMetadata.h
 * @brief Lightweight, zero-dependency audio tag reader for imported media.
 *
 * Extracts Title, Artist, and Album metadata across:
 *  - ID3v2 (v2.2 / v2.3 / v2.4: Latin-1, UTF-16 BOM, UTF-16BE, UTF-8) + ID3v1
 *  - FLAC Vorbis Comments (METADATA_BLOCK_VORBIS_COMMENT)
 *  - Ogg Vorbis & Ogg Opus Vorbis Comments
 *  - MP4 / M4A / ALAC / AAC (moov/udta/meta/ilst: ©nam, ©ART, aART, ©alb)
 *  - WAV RIFF LIST/INFO (INAM, IART, IPRD) and embedded id3/ID3 chunks
 *  - AIFF NAME/AUTH and embedded ID3 chunks
 *  - JUCE AudioFormatReader::metadataValues fallback
 */

#include <juce_core/juce_core.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace carta {

struct AudioTags {
    juce::String title;
    juce::String artist;
    juce::String album;

    bool hasTitle() const noexcept { return title.trim().isNotEmpty(); }

    /**
     * Formats `"<Title> - <Artist>"` when both are present, `"<Title>"` when only title is
     * present, or falls back to the filename without extension.
     */
    juce::String displayTitle(const juce::File& fallbackFile) const {
        const auto t = title.replaceCharacters("\r\n", "  ").trim();
        const auto a = artist.replaceCharacters("\r\n", "  ").trim();
        if (t.isNotEmpty() && a.isNotEmpty()) {
            return t + " - " + a;
        }
        if (t.isNotEmpty()) {
            return t;
        }
        return fallbackFile.getFileNameWithoutExtension().replaceCharacters("\r\n", "  ").trim();
    }
};

namespace detail {

inline juce::String cleanTagText(const juce::String& raw) {
    return raw.replaceCharacters("\r\n\t", "   ").trim();
}

inline void mergeTags(AudioTags& dst, const AudioTags& src) {
    if (dst.title.isEmpty() && src.title.isNotEmpty()) {
        dst.title = cleanTagText(src.title);
    }
    if (dst.artist.isEmpty() && src.artist.isNotEmpty()) {
        dst.artist = cleanTagText(src.artist);
    }
    if (dst.album.isEmpty() && src.album.isNotEmpty()) {
        dst.album = cleanTagText(src.album);
    }
}

inline std::uint16_t readBE16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) | p[1]);
}

inline std::uint32_t readBE24(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 16) | (static_cast<std::uint32_t>(p[1]) << 8) |
           static_cast<std::uint32_t>(p[2]);
}

inline std::uint32_t readBE32(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

inline std::uint32_t readLE32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

inline std::uint32_t readSyncSafe32(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0] & 0x7fu) << 21) |
           (static_cast<std::uint32_t>(p[1] & 0x7fu) << 14) |
           (static_cast<std::uint32_t>(p[2] & 0x7fu) << 7) |
           static_cast<std::uint32_t>(p[3] & 0x7fu);
}

inline juce::String decodeLatin1(const std::uint8_t* data, std::size_t len) {
    while (len > 0 && data[len - 1] == 0) {
        --len;
    }
    juce::String out;
    out.preallocateBytes(len * 2u);
    for (std::size_t i = 0; i < len; ++i) {
        if (data[i] == 0) {
            break;
        }
        out += static_cast<juce::juce_wchar>(data[i]);
    }
    return cleanTagText(out);
}

inline juce::String decodeUtf8(const std::uint8_t* data, std::size_t len) {
    std::size_t actual = 0;
    while (actual < len && data[actual] != 0) {
        ++actual;
    }
    return cleanTagText(juce::String::fromUTF8(reinterpret_cast<const char*>(data),
                                               static_cast<int>(actual)));
}

inline juce::String decodeUtf16(const std::uint8_t* data, std::size_t len, bool bigEndian) {
    if (len >= 2 && data[0] == 0xff && data[1] == 0xfe) {
        bigEndian = false;
        data += 2;
        len -= 2;
    } else if (len >= 2 && data[0] == 0xfe && data[1] == 0xff) {
        bigEndian = true;
        data += 2;
        len -= 2;
    }
    const std::size_t units = len / 2u;
    std::vector<juce::CharPointer_UTF16::CharType> buf;
    buf.reserve(units + 1u);
    for (std::size_t i = 0; i < units; ++i) {
        const std::uint16_t u =
            bigEndian ? static_cast<std::uint16_t>((data[i * 2] << 8) | data[i * 2 + 1])
                      : static_cast<std::uint16_t>(data[i * 2] | (data[i * 2 + 1] << 8));
        if (u == 0) {
            break;
        }
        buf.push_back(static_cast<juce::CharPointer_UTF16::CharType>(u));
    }
    buf.push_back(0);
    return cleanTagText(juce::String(juce::CharPointer_UTF16(buf.data())));
}

inline juce::String decodeId3TextFrame(const std::uint8_t* data, std::size_t len) {
    if (len < 2) {
        return {};
    }
    const std::uint8_t enc = data[0];
    ++data;
    --len;
    switch (enc) {
    case 0:
        return decodeLatin1(data, len);
    case 1:
        return decodeUtf16(data, len, false);
    case 2:
        return decodeUtf16(data, len, true);
    case 3:
        return decodeUtf8(data, len);
    default:
        return decodeUtf8(data, len);
    }
}

inline void parseId3v2Buffer(const std::uint8_t* buf, std::size_t bufLen, AudioTags& out) {
    if (bufLen < 10 || buf[0] != 'I' || buf[1] != 'D' || buf[2] != '3') {
        return;
    }
    const std::uint8_t major = buf[3];
    if (major < 2 || major > 4) {
        return;
    }
    const std::uint8_t flags = buf[5];
    const std::uint32_t tagSize = readSyncSafe32(buf + 6);
    const std::size_t tagEnd = std::min<std::size_t>(bufLen, 10u + static_cast<std::size_t>(tagSize));

    std::vector<std::uint8_t> unsyncBuf;
    const std::uint8_t* body = buf + 10;
    std::size_t bodyLen = tagEnd > 10 ? tagEnd - 10 : 0;

    if ((flags & 0x80u) != 0 && major < 4) {
        unsyncBuf.reserve(bodyLen);
        for (std::size_t i = 0; i < bodyLen; ++i) {
            unsyncBuf.push_back(body[i]);
            if (body[i] == 0xff && i + 1 < bodyLen && body[i + 1] == 0x00) {
                ++i;
            }
        }
        body = unsyncBuf.data();
        bodyLen = unsyncBuf.size();
    }

    std::size_t pos = 0;
    if ((flags & 0x40u) != 0 && bodyLen >= 4) {
        const std::uint32_t extSize = major == 4 ? readSyncSafe32(body) : (readBE32(body) + 4u);
        pos = std::min<std::size_t>(bodyLen, static_cast<std::size_t>(extSize));
    }

    juce::String albumArtist;
    while (pos < bodyLen) {
        if (body[pos] == 0) {
            break;
        }
        std::string frameId;
        std::uint32_t frameSize = 0;
        std::size_t headerLen = 0;
        std::uint16_t frameFlags = 0;

        if (major == 2) {
            if (pos + 6 > bodyLen) {
                break;
            }
            frameId.assign(reinterpret_cast<const char*>(body + pos), 3);
            frameSize = readBE24(body + pos + 3);
            headerLen = 6;
        } else {
            if (pos + 10 > bodyLen) {
                break;
            }
            frameId.assign(reinterpret_cast<const char*>(body + pos), 4);
            frameSize = major == 4 ? readSyncSafe32(body + pos + 4) : readBE32(body + pos + 4);
            frameFlags = readBE16(body + pos + 8);
            headerLen = 10;
        }
        pos += headerLen;
        if (frameSize == 0 || pos + frameSize > bodyLen) {
            break;
        }

        const std::uint8_t* fData = body + pos;
        std::size_t fLen = frameSize;
        std::vector<std::uint8_t> frameUnsync;
        if (major == 4 && (frameFlags & 0x0002u) != 0) {
            frameUnsync.reserve(fLen);
            for (std::size_t i = 0; i < fLen; ++i) {
                frameUnsync.push_back(fData[i]);
                if (fData[i] == 0xff && i + 1 < fLen && fData[i + 1] == 0x00) {
                    ++i;
                }
            }
            fData = frameUnsync.data();
            fLen = frameUnsync.size();
        }
        if (major == 4 && (frameFlags & 0x0001u) != 0 && fLen >= 4) {
            fData += 4;
            fLen -= 4;
        }

        if (frameId == "TIT2" || frameId == "TT2") {
            if (out.title.isEmpty()) {
                out.title = decodeId3TextFrame(fData, fLen);
            }
        } else if (frameId == "TPE1" || frameId == "TP1") {
            if (out.artist.isEmpty()) {
                out.artist = decodeId3TextFrame(fData, fLen);
            }
        } else if (frameId == "TPE2" || frameId == "TP2") {
            if (albumArtist.isEmpty()) {
                albumArtist = decodeId3TextFrame(fData, fLen);
            }
        } else if (frameId == "TALB" || frameId == "TAL") {
            if (out.album.isEmpty()) {
                out.album = decodeId3TextFrame(fData, fLen);
            }
        }
        pos += frameSize;
    }

    if (out.artist.isEmpty() && albumArtist.isNotEmpty()) {
        out.artist = albumArtist;
    }
}

inline void parseVorbisCommentBlock(const std::uint8_t* data, std::size_t len, AudioTags& out) {
    if (len < 8) {
        return;
    }
    std::size_t pos = 0;
    const std::uint32_t vendorLen = readLE32(data + pos);
    pos += 4;
    if (vendorLen > len - pos) {
        return;
    }
    pos += vendorLen;
    if (pos + 4 > len) {
        return;
    }
    const std::uint32_t count = readLE32(data + pos);
    pos += 4;
    juce::String albumArtist;
    for (std::uint32_t i = 0; i < count && i < 2048u && pos + 4 <= len; ++i) {
        const std::uint32_t clen = readLE32(data + pos);
        pos += 4;
        if (clen > len - pos) {
            break;
        }
        const juce::String entry =
            juce::String::fromUTF8(reinterpret_cast<const char*>(data + pos), static_cast<int>(clen));
        pos += clen;
        const int eq = entry.indexOfChar('=');
        if (eq <= 0) {
            continue;
        }
        const auto key = entry.substring(0, eq).trim().toUpperCase();
        const auto val = cleanTagText(entry.substring(eq + 1));
        if (val.isEmpty()) {
            continue;
        }
        if (key == "TITLE" && out.title.isEmpty()) {
            out.title = val;
        } else if (key == "ARTIST" && out.artist.isEmpty()) {
            out.artist = val;
        } else if (key == "ALBUMARTIST" && albumArtist.isEmpty()) {
            albumArtist = val;
        } else if (key == "ALBUM" && out.album.isEmpty()) {
            out.album = val;
        }
    }
    if (out.artist.isEmpty() && albumArtist.isNotEmpty()) {
        out.artist = albumArtist;
    }
}

inline void parseFlacTags(juce::FileInputStream& in, AudioTags& out) {
    std::uint8_t hdr[4]{};
    in.setPosition(0);
    if (in.read(hdr, 4) != 4) {
        return;
    }
    // Skip leading ID3v2 tag if present before "fLaC"
    if (hdr[0] == 'I' && hdr[1] == 'D' && hdr[2] == '3') {
        std::uint8_t id3h[10]{};
        in.setPosition(0);
        if (in.read(id3h, 10) != 10) {
            return;
        }
        const std::uint32_t id3Size = readSyncSafe32(id3h + 6);
        in.setPosition(10 + static_cast<juce::int64>(id3Size));
        if (in.read(hdr, 4) != 4) {
            return;
        }
    }
    if (std::memcmp(hdr, "fLaC", 4) != 0) {
        return;
    }
    for (int block = 0; block < 64; ++block) {
        std::uint8_t bh[4]{};
        if (in.read(bh, 4) != 4) {
            break;
        }
        const bool isLast = (bh[0] & 0x80u) != 0;
        const std::uint8_t type = bh[0] & 0x7fu;
        const std::uint32_t size = readBE24(bh + 1);
        if (type == 4 && size <= 1024u * 1024u) {
            std::vector<std::uint8_t> buf(size);
            if (in.read(buf.data(), static_cast<int>(size)) == static_cast<int>(size)) {
                parseVorbisCommentBlock(buf.data(), buf.size(), out);
            }
            break;
        }
        if (isLast || !in.setPosition(in.getPosition() + static_cast<juce::int64>(size))) {
            break;
        }
    }
}

inline void parseOggTags(juce::FileInputStream& in, AudioTags& out) {
    in.setPosition(0);
    const auto readLen = static_cast<int>(std::min<juce::int64>(in.getTotalLength(), 131072));
    if (readLen < 32) {
        return;
    }
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(readLen));
    if (in.read(buf.data(), readLen) != readLen) {
        return;
    }
    if (std::memcmp(buf.data(), "OggS", 4) != 0) {
        return;
    }
    // Look for "\x03vorbis" or "OpusTags" in the initial pages
    for (std::size_t i = 0; i + 8 < buf.size(); ++i) {
        if (buf[i] == 0x03 && std::memcmp(buf.data() + i + 1, "vorbis", 6) == 0) {
            parseVorbisCommentBlock(buf.data() + i + 7, buf.size() - (i + 7), out);
            return;
        }
        if (std::memcmp(buf.data() + i, "OpusTags", 8) == 0) {
            parseVorbisCommentBlock(buf.data() + i + 8, buf.size() - (i + 8), out);
            return;
        }
    }
}

inline void parseMp4Ilst(const std::uint8_t* buf, std::size_t len, AudioTags& out) {
    juce::String albumArtist;
    std::size_t pos = 0;
    while (pos + 8 <= len) {
        const std::uint32_t atomSize = readBE32(buf + pos);
        if (atomSize < 8 || pos + atomSize > len) {
            break;
        }
        const std::uint8_t* type = buf + pos + 4;
        const bool isTitle = (type[0] == 0xa9 && type[1] == 'n' && type[2] == 'a' && type[3] == 'm');
        const bool isArtist = (type[0] == 0xa9 && type[1] == 'A' && type[2] == 'R' && type[3] == 'T');
        const bool isAlbumArtist =
            (type[0] == 'a' && type[1] == 'A' && type[2] == 'R' && type[3] == 'T');
        const bool isAlbum = (type[0] == 0xa9 && type[1] == 'a' && type[2] == 'l' && type[3] == 'b');
        if (isTitle || isArtist || isAlbumArtist || isAlbum) {
            std::size_t cpos = pos + 8;
            const std::size_t cend = pos + atomSize;
            while (cpos + 16 <= cend) {
                const std::uint32_t dSize = readBE32(buf + cpos);
                if (dSize < 16 || cpos + dSize > cend) {
                    break;
                }
                if (std::memcmp(buf + cpos + 4, "data", 4) == 0) {
                    const std::uint32_t dataType = readBE32(buf + cpos + 8);
                    const std::uint8_t* payload = buf + cpos + 16;
                    const std::size_t payloadLen = dSize - 16;
                    juce::String val;
                    if (dataType == 1) {
                        val = decodeUtf8(payload, payloadLen);
                    } else if (dataType == 2) {
                        val = decodeUtf16(payload, payloadLen, true);
                    }
                    if (val.isNotEmpty()) {
                        if (isTitle && out.title.isEmpty()) {
                            out.title = val;
                        } else if (isArtist && out.artist.isEmpty()) {
                            out.artist = val;
                        } else if (isAlbumArtist && albumArtist.isEmpty()) {
                            albumArtist = val;
                        } else if (isAlbum && out.album.isEmpty()) {
                            out.album = val;
                        }
                    }
                    break;
                }
                cpos += dSize;
            }
        }
        pos += atomSize;
    }
    if (out.artist.isEmpty() && albumArtist.isNotEmpty()) {
        out.artist = albumArtist;
    }
}

inline void scanMp4Container(juce::FileInputStream& in, juce::int64 start, juce::int64 end,
                             int depth, AudioTags& out) {
    if (depth > 6 || start >= end) {
        return;
    }
    juce::int64 pos = start;
    while (pos + 8 <= end) {
        if (!in.setPosition(pos)) {
            break;
        }
        std::uint8_t hdr[8]{};
        if (in.read(hdr, 8) != 8) {
            break;
        }
        juce::int64 size = static_cast<juce::int64>(readBE32(hdr));
        juce::int64 headerLen = 8;
        if (size == 1) {
            std::uint8_t ext[8]{};
            if (in.read(ext, 8) != 8) {
                break;
            }
            size = (static_cast<juce::int64>(readBE32(ext)) << 32) |
                   static_cast<juce::int64>(readBE32(ext + 4));
            headerLen = 16;
        } else if (size == 0) {
            size = end - pos;
        }
        if (size < headerLen || pos + size > end) {
            break;
        }
        const juce::int64 bodyStart = pos + headerLen;
        const juce::int64 bodyEnd = pos + size;
        if (std::memcmp(hdr + 4, "moov", 4) == 0 || std::memcmp(hdr + 4, "udta", 4) == 0) {
            scanMp4Container(in, bodyStart, bodyEnd, depth + 1, out);
        } else if (std::memcmp(hdr + 4, "meta", 4) == 0) {
            // Standard ISO meta box has 4-byte version/flags before children
            if (bodyStart + 4 <= bodyEnd) {
                scanMp4Container(in, bodyStart + 4, bodyEnd, depth + 1, out);
            }
        } else if (std::memcmp(hdr + 4, "ilst", 4) == 0) {
            const juce::int64 ilstLen = bodyEnd - bodyStart;
            if (ilstLen > 0 && ilstLen <= 1024 * 1024) {
                std::vector<std::uint8_t> buf(static_cast<std::size_t>(ilstLen));
                if (in.setPosition(bodyStart) &&
                    in.read(buf.data(), static_cast<int>(ilstLen)) == static_cast<int>(ilstLen)) {
                    parseMp4Ilst(buf.data(), buf.size(), out);
                }
            }
        }
        pos = bodyEnd;
    }
}

inline void parseRiffWavTags(juce::FileInputStream& in, AudioTags& out) {
    const juce::int64 total = in.getTotalLength();
    if (total < 12) {
        return;
    }
    std::uint8_t riff[12]{};
    in.setPosition(0);
    if (in.read(riff, 12) != 12 || std::memcmp(riff, "RIFF", 4) != 0 ||
        std::memcmp(riff + 8, "WAVE", 4) != 0) {
        return;
    }
    juce::int64 pos = 12;
    for (int chunk = 0; chunk < 256 && pos + 8 <= total; ++chunk) {
        if (!in.setPosition(pos)) {
            break;
        }
        std::uint8_t ch[8]{};
        if (in.read(ch, 8) != 8) {
            break;
        }
        const std::uint32_t csize = readLE32(ch + 4);
        const juce::int64 dataStart = pos + 8;
        const juce::int64 nextPos = dataStart + static_cast<juce::int64>(csize) + (csize & 1u);
        if (nextPos > total + 1) {
            break;
        }
        if (std::memcmp(ch, "LIST", 4) == 0 && csize >= 4 && csize <= 1024u * 1024u) {
            std::vector<std::uint8_t> buf(csize);
            if (in.read(buf.data(), static_cast<int>(csize)) == static_cast<int>(csize) &&
                std::memcmp(buf.data(), "INFO", 4) == 0) {
                std::size_t p = 4;
                while (p + 8 <= buf.size()) {
                    const std::uint32_t s = readLE32(buf.data() + p + 4);
                    if (p + 8 + s > buf.size()) {
                        break;
                    }
                    const auto val = decodeUtf8(buf.data() + p + 8, s);
                    if (std::memcmp(buf.data() + p, "INAM", 4) == 0 && out.title.isEmpty()) {
                        out.title = val;
                    } else if (std::memcmp(buf.data() + p, "IART", 4) == 0 && out.artist.isEmpty()) {
                        out.artist = val;
                    } else if (std::memcmp(buf.data() + p, "IPRD", 4) == 0 && out.album.isEmpty()) {
                        out.album = val;
                    }
                    p += 8 + s + (s & 1u);
                }
            }
        } else if ((std::memcmp(ch, "id3 ", 4) == 0 || std::memcmp(ch, "ID3 ", 4) == 0) &&
                   csize >= 10 && csize <= 2u * 1024u * 1024u) {
            std::vector<std::uint8_t> buf(csize);
            if (in.read(buf.data(), static_cast<int>(csize)) == static_cast<int>(csize)) {
                parseId3v2Buffer(buf.data(), buf.size(), out);
            }
        }
        pos = nextPos;
    }
}

inline void parseAiffTags(juce::FileInputStream& in, AudioTags& out) {
    const juce::int64 total = in.getTotalLength();
    if (total < 12) {
        return;
    }
    std::uint8_t form[12]{};
    in.setPosition(0);
    if (in.read(form, 12) != 12 || std::memcmp(form, "FORM", 4) != 0 ||
        (std::memcmp(form + 8, "AIFF", 4) != 0 && std::memcmp(form + 8, "AIFC", 4) != 0)) {
        return;
    }
    juce::int64 pos = 12;
    for (int chunk = 0; chunk < 256 && pos + 8 <= total; ++chunk) {
        if (!in.setPosition(pos)) {
            break;
        }
        std::uint8_t ch[8]{};
        if (in.read(ch, 8) != 8) {
            break;
        }
        const std::uint32_t csize = readBE32(ch + 4);
        const juce::int64 dataStart = pos + 8;
        const juce::int64 nextPos = dataStart + static_cast<juce::int64>(csize) + (csize & 1u);
        if (nextPos > total + 1) {
            break;
        }
        if ((std::memcmp(ch, "NAME", 4) == 0 || std::memcmp(ch, "AUTH", 4) == 0) && csize > 0 &&
            csize <= 65536u) {
            std::vector<std::uint8_t> buf(csize);
            if (in.read(buf.data(), static_cast<int>(csize)) == static_cast<int>(csize)) {
                const auto val = decodeUtf8(buf.data(), buf.size());
                if (std::memcmp(ch, "NAME", 4) == 0 && out.title.isEmpty()) {
                    out.title = val;
                } else if (std::memcmp(ch, "AUTH", 4) == 0 && out.artist.isEmpty()) {
                    out.artist = val;
                }
            }
        } else if (std::memcmp(ch, "ID3 ", 4) == 0 && csize >= 10 &&
                   csize <= 2u * 1024u * 1024u) {
            std::vector<std::uint8_t> buf(csize);
            if (in.read(buf.data(), static_cast<int>(csize)) == static_cast<int>(csize)) {
                parseId3v2Buffer(buf.data(), buf.size(), out);
            }
        }
        pos = nextPos;
    }
}

inline void parseJuceMetadataValues(const juce::StringPairArray& meta, AudioTags& out) {
    const auto& keys = meta.getAllKeys();
    juce::String albumArtist;
    for (int i = 0; i < keys.size(); ++i) {
        const auto k = keys[i].trim().toLowerCase();
        const auto v = cleanTagText(meta.getValue(keys[i], {}));
        if (v.isEmpty()) {
            continue;
        }
        if ((k == "title" || k == "inam" || k == "name" || k == "tit2") && out.title.isEmpty()) {
            out.title = v;
        } else if ((k == "artist" || k == "iart" || k == "auth" || k == "tpe1") &&
                   out.artist.isEmpty()) {
            out.artist = v;
        } else if ((k == "albumartist" || k == "album_artist" || k == "tpe2") &&
                   albumArtist.isEmpty()) {
            albumArtist = v;
        } else if ((k == "album" || k == "iprd" || k == "talb") && out.album.isEmpty()) {
            out.album = v;
        }
    }
    if (out.artist.isEmpty() && albumArtist.isNotEmpty()) {
        out.artist = albumArtist;
    }
}

} // namespace detail

/**
 * Extracts Title, Artist, and Album metadata from `file` (and optionally JUCE reader
 * `metadataValues`). Never throws and bounds all reads safely on malformed files.
 */
inline AudioTags readAudioMetadata(const juce::File& file,
                                   const juce::StringPairArray& readerMeta = {}) {
    AudioTags tags;
    if (file.existsAsFile()) {
        juce::FileInputStream in(file);
        if (in.openedOk()) {
            const juce::int64 total = in.getTotalLength();
            std::uint8_t magic[12]{};
            const int nMagic = in.read(magic, 12);

            // 1. Leading ID3v2 (MP3, or FLAC with leading ID3v2)
            if (nMagic >= 10 && magic[0] == 'I' && magic[1] == 'D' && magic[2] == '3') {
                const std::uint32_t id3Size = detail::readSyncSafe32(magic + 6);
                const std::size_t toRead = static_cast<std::size_t>(
                    std::min<juce::int64>(total, std::min<juce::int64>(2LL * 1024 * 1024,
                                                                       10LL + id3Size)));
                std::vector<std::uint8_t> buf(toRead);
                if (in.setPosition(0) &&
                    in.read(buf.data(), static_cast<int>(toRead)) == static_cast<int>(toRead)) {
                    detail::parseId3v2Buffer(buf.data(), buf.size(), tags);
                }
            }

            // 2. Container-specific metadata
            if (nMagic >= 4 && std::memcmp(magic, "fLaC", 4) == 0) {
                AudioTags flacTags;
                detail::parseFlacTags(in, flacTags);
                detail::mergeTags(tags, flacTags);
            } else if (nMagic >= 4 && magic[0] == 'I' && magic[1] == 'D' && magic[2] == '3') {
                // Could be FLAC wrapped with leading ID3v2
                AudioTags flacTags;
                detail::parseFlacTags(in, flacTags);
                detail::mergeTags(tags, flacTags);
            } else if (nMagic >= 4 && std::memcmp(magic, "OggS", 4) == 0) {
                AudioTags oggTags;
                detail::parseOggTags(in, oggTags);
                detail::mergeTags(tags, oggTags);
            } else if (nMagic >= 8 && std::memcmp(magic + 4, "ftyp", 4) == 0) {
                AudioTags mp4Tags;
                detail::scanMp4Container(in, 0, total, 0, mp4Tags);
                detail::mergeTags(tags, mp4Tags);
            } else if (nMagic >= 12 && std::memcmp(magic, "RIFF", 4) == 0 &&
                       std::memcmp(magic + 8, "WAVE", 4) == 0) {
                AudioTags wavTags;
                detail::parseRiffWavTags(in, wavTags);
                detail::mergeTags(tags, wavTags);
            } else if (nMagic >= 12 && std::memcmp(magic, "FORM", 4) == 0 &&
                       (std::memcmp(magic + 8, "AIFF", 4) == 0 ||
                        std::memcmp(magic + 8, "AIFC", 4) == 0)) {
                AudioTags aiffTags;
                detail::parseAiffTags(in, aiffTags);
                detail::mergeTags(tags, aiffTags);
            }

            // 3. Trailing ID3v1 fallback (128 bytes at EOF starting with "TAG")
            if ((!tags.hasTitle() || tags.artist.isEmpty()) && total >= 128) {
                std::uint8_t id3v1[128]{};
                if (in.setPosition(total - 128) && in.read(id3v1, 128) == 128 &&
                    std::memcmp(id3v1, "TAG", 3) == 0) {
                    AudioTags v1;
                    v1.title = detail::decodeLatin1(id3v1 + 3, 30);
                    v1.artist = detail::decodeLatin1(id3v1 + 33, 30);
                    v1.album = detail::decodeLatin1(id3v1 + 63, 30);
                    detail::mergeTags(tags, v1);
                }
            }
        }
    }

    // 4. JUCE AudioFormatReader::metadataValues fallback
    if (readerMeta.size() > 0) {
        AudioTags jTags;
        detail::parseJuceMetadataValues(readerMeta, jTags);
        detail::mergeTags(tags, jTags);
    }

    return tags;
}

} // namespace carta
