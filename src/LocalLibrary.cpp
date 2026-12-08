#include "LocalLibrary.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <system_error>

namespace blitzdj
{
    namespace
    {
        namespace fs = std::filesystem;

        constexpr std::size_t MAX_TEXT_FRAME = 4096;
        constexpr std::size_t MAX_OGG_PROBE = 64 * 1024;
        constexpr std::size_t MAX_OGG_PACKET = 16 * 1024 * 1024;
        constexpr std::size_t MAX_OGG_SCAN = MAX_OGG_PACKET + 1024 * 1024;
        constexpr const char* URI_PREFIX = "file://";

        struct Tags
        {
            std::string title;
            std::vector<std::string> artists;
            std::string album;
            int durationMs = 0;
        };

        std::string trim(const std::string& value)
        {
            const auto start = value.find_first_not_of(" \t\r\n");

            if (start == std::string::npos)
            {
                return {};
            }

            const auto end = value.find_last_not_of(" \t\r\n");
            return value.substr(start, end - start + 1);
        }

        fs::path toPath(const std::string& utf8)
        {
#if defined(__cpp_char8_t)
            return fs::path(reinterpret_cast<const char8_t*>(utf8.c_str()));
#else
            return fs::u8path(utf8);
#endif
        }

        std::string fromPath(const fs::path& path)
        {
#if defined(__cpp_char8_t)
            const auto value = path.u8string();
            return std::string(value.begin(), value.end());
#else
            return path.u8string();
#endif
        }

        void appendUtf8(std::string& output, std::uint32_t code)
        {
            if (code < 0x80)
            {
                output.push_back(static_cast<char>(code));
            }
            else if (code < 0x800)
            {
                output.push_back(static_cast<char>(0xC0 | (code >> 6)));
                output.push_back(static_cast<char>(0x80 | (code & 0x3F)));
            }
            else if (code < 0x10000)
            {
                output.push_back(static_cast<char>(0xE0 | (code >> 12)));
                output.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                output.push_back(static_cast<char>(0x80 | (code & 0x3F)));
            }
            else
            {
                output.push_back(static_cast<char>(0xF0 | (code >> 18)));
                output.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
                output.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                output.push_back(static_cast<char>(0x80 | (code & 0x3F)));
            }
        }

        std::uint32_t foldCodePoint(std::uint32_t code)
        {
            if (code >= 0xC0 && code <= 0xDE && code != 0xD7)
            {
                return code + 0x20;
            }

            if (code == 0x130)
            {
                return 'i';
            }

            if (code == 0x178)
            {
                return 0xFF;
            }

            if (code == 0x17F)
            {
                return 's';
            }

            const bool evenUpper = (code >= 0x100 && code <= 0x137) || (code >= 0x14A && code <= 0x177);
            const bool oddUpper = (code >= 0x139 && code <= 0x148) || (code >= 0x179 && code <= 0x17E);

            if ((evenUpper && code % 2 == 0) || (oddUpper && code % 2 != 0))
            {
                return code + 1;
            }

            return code;
        }

        std::string lower(const std::string& value)
        {
            std::string output;
            output.reserve(value.size());

            for (std::size_t i = 0; i < value.size(); ++i)
            {
                const auto first = static_cast<unsigned char>(value[i]);
                const auto second = i + 1 < value.size() ? static_cast<unsigned char>(value[i + 1]) : 0;

                if (first >= 0xC3 && first <= 0xC5 && (second & 0xC0) == 0x80)
                {
                    appendUtf8(output, foldCodePoint(((first & 0x1F) << 6) | (second & 0x3F)));
                    ++i;
                }
                else if (first >= 'A' && first <= 'Z')
                {
                    output.push_back(static_cast<char>(first - 'A' + 'a'));
                }
                else
                {
                    output.push_back(value[i]);
                }
            }

            return output;
        }

        bool isValidUtf8(const std::string& value)
        {
            std::size_t position = 0;

            while (position < value.size())
            {
                const auto first = static_cast<unsigned char>(value[position]);
                std::size_t length = 1;
                std::uint32_t code = first;
                std::uint32_t minimum = 0;

                if ((first & 0xE0) == 0xC0)
                {
                    length = 2;
                    code = first & 0x1F;
                    minimum = 0x80;
                }
                else if ((first & 0xF0) == 0xE0)
                {
                    length = 3;
                    code = first & 0x0F;
                    minimum = 0x800;
                }
                else if ((first & 0xF8) == 0xF0)
                {
                    length = 4;
                    code = first & 0x07;
                    minimum = 0x10000;
                }
                else if (first >= 0x80)
                {
                    return false;
                }

                if (position + length > value.size())
                {
                    return false;
                }

                for (std::size_t i = 1; i < length; ++i)
                {
                    const auto next = static_cast<unsigned char>(value[position + i]);

                    if ((next & 0xC0) != 0x80)
                    {
                        return false;
                    }

                    code = (code << 6) | (next & 0x3F);
                }

                if (code < minimum || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))
                {
                    return false;
                }

                position += length;
            }

            return true;
        }

        std::string toValidUtf8(const std::string& value)
        {
            if (isValidUtf8(value))
            {
                return value;
            }

            static constexpr std::array<std::uint16_t, 32> windows1252 = {
                0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
                0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
                0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
                0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178
            };

            std::string output;
            output.reserve(value.size() * 2);

            for (unsigned char c : value)
            {
                appendUtf8(output, c >= 0x80 && c <= 0x9F ? windows1252[c - 0x80] : c);
            }

            return output;
        }

        std::string latin1ToUtf8(const std::string& value)
        {
            std::string output;
            output.reserve(value.size());

            for (unsigned char c : value)
            {
                appendUtf8(output, c);
            }

            return output;
        }

        std::string utf16ToUtf8(const std::string& bytes, bool bigEndian)
        {
            std::string output;

            for (std::size_t i = 0; i + 1 < bytes.size(); i += 2)
            {
                const auto a = static_cast<unsigned char>(bytes[i]);
                const auto b = static_cast<unsigned char>(bytes[i + 1]);
                std::uint32_t unit = bigEndian ? (a << 8) | b : (b << 8) | a;

                if (unit >= 0xD800 && unit <= 0xDBFF && i + 3 < bytes.size())
                {
                    const auto c = static_cast<unsigned char>(bytes[i + 2]);
                    const auto d = static_cast<unsigned char>(bytes[i + 3]);
                    const std::uint32_t low = bigEndian ? (c << 8) | d : (d << 8) | c;

                    if (low >= 0xDC00 && low <= 0xDFFF)
                    {
                        unit = 0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00);
                        i += 2;
                    }
                }

                if (unit >= 0xD800 && unit <= 0xDFFF)
                {
                    unit = 0xFFFD;
                }

                appendUtf8(output, unit);
            }

            return output;
        }

        std::vector<std::string> splitValues(const std::string& value)
        {
            std::vector<std::string> values;
            std::string current;

            for (char c : value)
            {
                if (c == '\0')
                {
                    if (!trim(current).empty())
                    {
                        values.push_back(trim(current));
                    }

                    current.clear();
                }
                else
                {
                    current.push_back(c);
                }
            }

            if (!trim(current).empty())
            {
                values.push_back(trim(current));
            }

            return values;
        }

        std::vector<std::string> decodeId3Text(const std::string& data)
        {
            if (data.empty())
            {
                return {};
            }

            const auto encoding = static_cast<unsigned char>(data[0]);
            const std::string body = data.substr(1);

            if (encoding == 0)
            {
                return splitValues(latin1ToUtf8(body));
            }

            if (encoding == 3)
            {
                return splitValues(body);
            }

            std::vector<std::string> values;
            std::size_t start = 0;

            while (start + 1 < body.size())
            {
                std::size_t end = start;

                while (end + 1 < body.size() && !(body[end] == '\0' && body[end + 1] == '\0'))
                {
                    end += 2;
                }

                std::string part = body.substr(start, end - start);
                bool bigEndian = encoding == 2;

                if (part.size() >= 2)
                {
                    const auto first = static_cast<unsigned char>(part[0]);
                    const auto second = static_cast<unsigned char>(part[1]);

                    if (first == 0xFF && second == 0xFE)
                    {
                        bigEndian = false;
                        part = part.substr(2);
                    }
                    else if (first == 0xFE && second == 0xFF)
                    {
                        bigEndian = true;
                        part = part.substr(2);
                    }
                }

                const auto text = trim(utf16ToUtf8(part, bigEndian));

                if (!text.empty())
                {
                    values.push_back(text);
                }

                start = end + 2;
            }

            return values;
        }

        std::uint32_t synchsafe(const unsigned char* bytes)
        {
            return (static_cast<std::uint32_t>(bytes[0] & 0x7F) << 21) |
                (static_cast<std::uint32_t>(bytes[1] & 0x7F) << 14) |
                (static_cast<std::uint32_t>(bytes[2] & 0x7F) << 7) |
                static_cast<std::uint32_t>(bytes[3] & 0x7F);
        }

        std::uint32_t bigEndian32(const unsigned char* bytes)
        {
            return (static_cast<std::uint32_t>(bytes[0]) << 24) |
                (static_cast<std::uint32_t>(bytes[1]) << 16) |
                (static_cast<std::uint32_t>(bytes[2]) << 8) |
                static_cast<std::uint32_t>(bytes[3]);
        }

        std::uint32_t littleEndian32(const unsigned char* bytes)
        {
            return static_cast<std::uint32_t>(bytes[0]) |
                (static_cast<std::uint32_t>(bytes[1]) << 8) |
                (static_cast<std::uint32_t>(bytes[2]) << 16) |
                (static_cast<std::uint32_t>(bytes[3]) << 24);
        }

        void applyId3Frame(Tags& tags, const std::string& id, const std::string& data)
        {
            const auto values = decodeId3Text(data);

            if (values.empty())
            {
                return;
            }

            if (id == "TIT2" || id == "TT2")
            {
                tags.title = values.front();
            }
            else if (id == "TPE1" || id == "TP1")
            {
                tags.artists.clear();

                for (const auto& value : values)
                {
                    std::size_t start = 0;

                    while (start <= value.size())
                    {
                        auto end = value.find(" / ", start);

                        if (end == std::string::npos)
                        {
                            end = value.size();
                        }

                        const auto name = trim(value.substr(start, end - start));

                        if (!name.empty())
                        {
                            tags.artists.push_back(name);
                        }

                        start = end + 3;
                    }
                }
            }
            else if (id == "TALB" || id == "TAL")
            {
                tags.album = values.front();
            }
            else if (id == "TLEN" || id == "TLE")
            {
                try
                {
                    tags.durationMs = std::max(0, std::stoi(values.front()));
                }
                catch (...)
                {
                }
            }
        }

        bool readId3v2(std::ifstream& file, Tags& tags)
        {
            unsigned char header[10] = {};
            file.seekg(0);

            if (!file.read(reinterpret_cast<char*>(header), 10) ||
                header[0] != 'I' || header[1] != 'D' || header[2] != '3')
            {
                return false;
            }

            const int version = header[3];
            const bool extended = (header[5] & 0x40) != 0;
            const std::uint32_t tagSize = synchsafe(header + 6);
            const std::streamoff end = 10 + static_cast<std::streamoff>(tagSize);

            if (extended && version >= 3)
            {
                unsigned char size[4] = {};

                if (!file.read(reinterpret_cast<char*>(size), 4))
                {
                    return false;
                }

                const std::uint32_t extendedSize = version == 4 ? synchsafe(size) : bigEndian32(size) + 4;
                file.seekg(10 + static_cast<std::streamoff>(extendedSize));
            }

            const int idLength = version == 2 ? 3 : 4;
            const int headerLength = version == 2 ? 6 : 10;

            while (file && file.tellg() + static_cast<std::streamoff>(headerLength) <= end)
            {
                unsigned char frame[10] = {};

                if (!file.read(reinterpret_cast<char*>(frame), headerLength) || frame[0] == 0)
                {
                    break;
                }

                const std::string id(reinterpret_cast<const char*>(frame), static_cast<std::size_t>(idLength));
                std::uint32_t size = 0;

                if (version == 2)
                {
                    size = (static_cast<std::uint32_t>(frame[3]) << 16) |
                        (static_cast<std::uint32_t>(frame[4]) << 8) |
                        static_cast<std::uint32_t>(frame[5]);
                }
                else if (version == 4)
                {
                    size = synchsafe(frame + 4);
                }
                else
                {
                    size = bigEndian32(frame + 4);
                }

                if (size == 0 || file.tellg() + static_cast<std::streamoff>(size) > end)
                {
                    break;
                }

                if (id[0] == 'T' && size <= MAX_TEXT_FRAME)
                {
                    std::string data(size, '\0');

                    if (!file.read(&data[0], static_cast<std::streamsize>(size)))
                    {
                        break;
                    }

                    applyId3Frame(tags, id, data);
                }
                else
                {
                    file.seekg(static_cast<std::streamoff>(size), std::ios::cur);
                }
            }

            file.clear();
            return true;
        }

        void readId3v1(std::ifstream& file, Tags& tags)
        {
            file.clear();
            file.seekg(0, std::ios::end);

            if (file.tellg() < 128)
            {
                return;
            }

            file.seekg(-128, std::ios::end);

            char data[128] = {};

            if (!file.read(data, 128) || std::string(data, 3) != "TAG")
            {
                return;
            }

            auto field = [&data](int offset)
            {
                std::string value(data + offset, 30);
                value.resize(std::min(value.size(), value.find('\0')));
                return trim(latin1ToUtf8(value));
            };

            if (tags.title.empty())
            {
                tags.title = field(3);
            }

            if (tags.artists.empty() && !field(33).empty())
            {
                tags.artists.push_back(field(33));
            }

            if (tags.album.empty())
            {
                tags.album = field(63);
            }
        }

        void applyVorbisComment(Tags& tags, const std::string& comment)
        {
            const auto equals = comment.find('=');

            if (equals == std::string::npos)
            {
                return;
            }

            const auto key = lower(comment.substr(0, equals));
            const auto value = trim(comment.substr(equals + 1));

            if (value.empty())
            {
                return;
            }

            if (key == "title" && tags.title.empty())
            {
                tags.title = value;
            }
            else if (key == "artist")
            {
                tags.artists.push_back(value);
            }
            else if (key == "album" && tags.album.empty())
            {
                tags.album = value;
            }
        }

        void parseVorbisComments(const std::string& block, Tags& tags)
        {
            const auto* data = reinterpret_cast<const unsigned char*>(block.data());
            std::size_t position = 0;

            auto readLength = [&](std::uint32_t& value)
            {
                if (position + 4 > block.size())
                {
                    return false;
                }

                value = littleEndian32(data + position);
                position += 4;
                return true;
            };

            std::uint32_t vendor = 0;

            if (!readLength(vendor) || position + vendor > block.size())
            {
                return;
            }

            position += vendor;

            std::uint32_t count = 0;

            if (!readLength(count))
            {
                return;
            }

            for (std::uint32_t i = 0; i < count; ++i)
            {
                std::uint32_t length = 0;

                if (!readLength(length) || position + length > block.size())
                {
                    return;
                }

                applyVorbisComment(tags, block.substr(position, length));
                position += length;
            }
        }

        bool readFlac(std::ifstream& file, Tags& tags)
        {
            char magic[4] = {};
            file.seekg(0);

            if (!file.read(magic, 4) || std::string(magic, 4) != "fLaC")
            {
                return false;
            }

            bool last = false;

            while (!last && file)
            {
                unsigned char header[4] = {};

                if (!file.read(reinterpret_cast<char*>(header), 4))
                {
                    break;
                }

                last = (header[0] & 0x80) != 0;
                const int type = header[0] & 0x7F;
                const std::uint32_t length = (static_cast<std::uint32_t>(header[1]) << 16) |
                    (static_cast<std::uint32_t>(header[2]) << 8) |
                    static_cast<std::uint32_t>(header[3]);

                if (type == 0 && length >= 18)
                {
                    unsigned char info[18] = {};

                    if (!file.read(reinterpret_cast<char*>(info), 18))
                    {
                        break;
                    }

                    file.seekg(static_cast<std::streamoff>(length - 18), std::ios::cur);

                    const std::uint32_t sampleRate = (static_cast<std::uint32_t>(info[10]) << 12) |
                        (static_cast<std::uint32_t>(info[11]) << 4) |
                        (static_cast<std::uint32_t>(info[12]) >> 4);

                    const std::uint64_t samples = (static_cast<std::uint64_t>(info[13] & 0x0F) << 32) |
                        (static_cast<std::uint64_t>(info[14]) << 24) |
                        (static_cast<std::uint64_t>(info[15]) << 16) |
                        (static_cast<std::uint64_t>(info[16]) << 8) |
                        static_cast<std::uint64_t>(info[17]);

                    if (sampleRate > 0 && samples > 0)
                    {
                        tags.durationMs = static_cast<int>(samples * 1000 / sampleRate);
                    }
                }
                else if (type == 4 && length <= 1024 * 1024)
                {
                    std::string block(length, '\0');

                    if (!file.read(&block[0], static_cast<std::streamsize>(length)))
                    {
                        break;
                    }

                    parseVorbisComments(block, tags);
                }
                else
                {
                    file.seekg(static_cast<std::streamoff>(length), std::ios::cur);
                }
            }

            file.clear();
            return true;
        }

        constexpr std::uint32_t MAX_PICTURE = 16 * 1024 * 1024;

        struct Picture
        {
            std::string bytes;
            int type = -1;
        };

        std::string imageExtension(const std::string& bytes)
        {
            if (bytes.size() > 3 && static_cast<unsigned char>(bytes[0]) == 0xFF &&
                static_cast<unsigned char>(bytes[1]) == 0xD8)
            {
                return ".jpg";
            }

            if (bytes.size() > 8 && bytes.compare(0, 8, "\x89PNG\r\n\x1a\n") == 0)
            {
                return ".png";
            }

            return {};
        }

        void offerPicture(Picture& best, std::string bytes, int type)
        {
            if (imageExtension(bytes).empty())
            {
                return;
            }

            const bool better = best.bytes.empty() || (type == 3 && best.type != 3);

            if (better)
            {
                best.bytes = std::move(bytes);
                best.type = type;
            }
        }

        std::string removeUnsynchronisation(const std::string& data)
        {
            std::string output;
            output.reserve(data.size());

            for (std::size_t i = 0; i < data.size(); ++i)
            {
                output.push_back(data[i]);

                if (static_cast<unsigned char>(data[i]) == 0xFF && i + 1 < data.size() && data[i + 1] == '\0')
                {
                    ++i;
                }
            }

            return output;
        }

        std::size_t skipId3String(const std::string& data, std::size_t position, int encoding)
        {
            if (encoding == 1 || encoding == 2)
            {
                while (position + 1 < data.size())
                {
                    if (data[position] == '\0' && data[position + 1] == '\0')
                    {
                        return position + 2;
                    }

                    position += 2;
                }

                return std::string::npos;
            }

            const auto end = data.find('\0', position);
            return end == std::string::npos ? end : end + 1;
        }

        void parseId3Picture(Picture& best, const std::string& data, bool legacy)
        {
            if (data.size() < 4)
            {
                return;
            }

            const int encoding = static_cast<unsigned char>(data[0]);
            std::size_t position = 1;

            if (legacy)
            {
                position += 3;
            }
            else
            {
                position = data.find('\0', position);

                if (position == std::string::npos)
                {
                    return;
                }

                ++position;
            }

            if (position >= data.size())
            {
                return;
            }

            const int type = static_cast<unsigned char>(data[position]);
            position = skipId3String(data, position + 1, encoding);

            if (position == std::string::npos || position >= data.size())
            {
                return;
            }

            offerPicture(best, data.substr(position), type);
        }

        void readId3Picture(std::ifstream& file, Picture& best)
        {
            unsigned char header[10] = {};
            file.clear();
            file.seekg(0);

            if (!file.read(reinterpret_cast<char*>(header), 10) ||
                header[0] != 'I' || header[1] != 'D' || header[2] != '3')
            {
                return;
            }

            const int version = header[3];
            const bool tagUnsync = (header[5] & 0x80) != 0;
            const bool extended = (header[5] & 0x40) != 0;
            const std::streamoff end = 10 + static_cast<std::streamoff>(synchsafe(header + 6));

            if (extended && version >= 3)
            {
                unsigned char size[4] = {};

                if (!file.read(reinterpret_cast<char*>(size), 4))
                {
                    return;
                }

                const std::uint32_t extendedSize = version == 4 ? synchsafe(size) : bigEndian32(size) + 4;
                file.seekg(10 + static_cast<std::streamoff>(extendedSize));
            }

            const int idLength = version == 2 ? 3 : 4;
            const int headerLength = version == 2 ? 6 : 10;

            while (file && file.tellg() + static_cast<std::streamoff>(headerLength) <= end)
            {
                unsigned char frame[10] = {};

                if (!file.read(reinterpret_cast<char*>(frame), headerLength) || frame[0] == 0)
                {
                    break;
                }

                const std::string id(reinterpret_cast<const char*>(frame), static_cast<std::size_t>(idLength));
                std::uint32_t size = 0;

                if (version == 2)
                {
                    size = (static_cast<std::uint32_t>(frame[3]) << 16) |
                        (static_cast<std::uint32_t>(frame[4]) << 8) |
                        static_cast<std::uint32_t>(frame[5]);
                }
                else
                {
                    size = version == 4 ? synchsafe(frame + 4) : bigEndian32(frame + 4);
                }

                if (size == 0 || file.tellg() + static_cast<std::streamoff>(size) > end)
                {
                    break;
                }

                if ((id == "APIC" || id == "PIC") && size <= MAX_PICTURE)
                {
                    std::string data(size, '\0');

                    if (!file.read(&data[0], static_cast<std::streamsize>(size)))
                    {
                        break;
                    }

                    const bool frameUnsync = version == 4 && (frame[9] & 0x02) != 0;
                    const bool lengthIndicator = version == 4 && (frame[9] & 0x01) != 0;

                    if (lengthIndicator)
                    {
                        data.erase(0, std::min<std::size_t>(4, data.size()));
                    }

                    if (frameUnsync || (tagUnsync && version < 4))
                    {
                        data = removeUnsynchronisation(data);
                    }

                    parseId3Picture(best, data, id == "PIC");

                    if (best.type == 3)
                    {
                        return;
                    }
                }
                else
                {
                    file.seekg(static_cast<std::streamoff>(size), std::ios::cur);
                }
            }
        }

        void parseFlacPicture(Picture& best, const std::string& block)
        {
            const auto* data = reinterpret_cast<const unsigned char*>(block.data());
            std::size_t position = 0;

            auto read = [&](std::uint32_t& value)
            {
                if (position + 4 > block.size())
                {
                    return false;
                }

                value = bigEndian32(data + position);
                position += 4;
                return true;
            };

            std::uint32_t type = 0;
            std::uint32_t length = 0;

            if (!read(type) || !read(length) || length > block.size() - position)
            {
                return;
            }

            position += length;

            if (!read(length) || length > block.size() - position)
            {
                return;
            }

            position += length + 16;

            if (position > block.size() || !read(length) || length > block.size() - position)
            {
                return;
            }

            offerPicture(best, block.substr(position, length), static_cast<int>(type));
        }

        void readFlacPicture(std::ifstream& file, Picture& best)
        {
            char magic[4] = {};
            file.clear();
            file.seekg(0);

            if (!file.read(magic, 4) || std::string(magic, 4) != "fLaC")
            {
                return;
            }

            bool last = false;

            while (!last && file)
            {
                unsigned char header[4] = {};

                if (!file.read(reinterpret_cast<char*>(header), 4))
                {
                    break;
                }

                last = (header[0] & 0x80) != 0;
                const int type = header[0] & 0x7F;
                const std::uint32_t length = (static_cast<std::uint32_t>(header[1]) << 16) |
                    (static_cast<std::uint32_t>(header[2]) << 8) |
                    static_cast<std::uint32_t>(header[3]);

                if (type == 6 && length <= MAX_PICTURE)
                {
                    std::string block(length, '\0');

                    if (!file.read(&block[0], static_cast<std::streamsize>(length)))
                    {
                        break;
                    }

                    parseFlacPicture(best, block);

                    if (best.type == 3)
                    {
                        return;
                    }
                }
                else
                {
                    file.seekg(static_cast<std::streamoff>(length), std::ios::cur);
                }
            }
        }

        std::string findFolderArtwork(const fs::path& folder)
        {
            static const std::array<const char*, 5> names = {"cover", "folder", "front", "album", "albumart"};
            std::error_code error;
            std::map<std::size_t, fs::path> found;

            for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error))
            {
                if (!it->is_regular_file(error))
                {
                    continue;
                }

                const auto extension = lower(fromPath(it->path().extension()));

                if (extension != ".jpg" && extension != ".jpeg" && extension != ".png")
                {
                    continue;
                }

                const auto stem = lower(fromPath(it->path().stem()));

                for (std::size_t i = 0; i < names.size(); ++i)
                {
                    if (stem == names[i] && found.count(i) == 0)
                    {
                        found[i] = it->path();
                    }
                }
            }

            return found.empty() ? std::string() : fromPath(found.begin()->second);
        }

        struct OggStream
        {
            std::string packet;
            int packets = 0;
        };

        bool parseOggComments(const std::string& packet, Tags& tags)
        {
            for (const auto& marker : {std::string("\x03vorbis", 7), std::string("OpusTags")})
            {
                if (packet.compare(0, marker.size(), marker) == 0)
                {
                    parseVorbisComments(packet.substr(marker.size()), tags);
                    return true;
                }
            }

            return false;
        }

        void readOgg(std::ifstream& file, Tags& tags)
        {
            std::string probe(MAX_OGG_PROBE, '\0');
            file.seekg(0);
            file.read(&probe[0], static_cast<std::streamsize>(probe.size()));
            probe.resize(static_cast<std::size_t>(file.gcount()));
            file.clear();

            const auto first = probe.find("OggS");

            if (first == std::string::npos)
            {
                return;
            }

            file.seekg(static_cast<std::streamoff>(first));

            std::map<std::uint32_t, OggStream> streams;
            std::size_t scanned = 0;

            while (file && scanned < MAX_OGG_SCAN)
            {
                unsigned char header[27] = {};

                if (!file.read(reinterpret_cast<char*>(header), 27) ||
                    std::string(reinterpret_cast<char*>(header), 4) != "OggS")
                {
                    break;
                }

                unsigned char lacing[255] = {};
                const std::size_t segments = header[26];

                if (!file.read(reinterpret_cast<char*>(lacing), static_cast<std::streamsize>(segments)))
                {
                    break;
                }

                std::size_t length = 0;

                for (std::size_t i = 0; i < segments; ++i)
                {
                    length += lacing[i];
                }

                std::string body(length, '\0');
                file.read(&body[0], static_cast<std::streamsize>(length));
                body.resize(static_cast<std::size_t>(file.gcount()));
                scanned += 27 + segments + length;

                auto& stream = streams[littleEndian32(header + 14)];

                if ((header[5] & 0x01) == 0)
                {
                    stream.packet.clear();
                }

                std::size_t offset = 0;

                for (std::size_t i = 0; i < segments; ++i)
                {
                    const auto size = std::min<std::size_t>(lacing[i], body.size() - offset);
                    stream.packet.append(body, offset, size);
                    offset += size;

                    if (size < lacing[i])
                    {
                        break;
                    }

                    if (stream.packet.size() >= MAX_OGG_PACKET && parseOggComments(stream.packet, tags))
                    {
                        return;
                    }

                    if (lacing[i] < 255)
                    {
                        if (parseOggComments(stream.packet, tags))
                        {
                            return;
                        }

                        stream.packet.clear();
                        ++stream.packets;
                    }
                }

                const bool headersPassed = std::all_of(streams.begin(), streams.end(), [](const auto& entry)
                {
                    return entry.second.packets >= 2;
                });

                if (headersPassed)
                {
                    break;
                }
            }

            file.clear();

            for (const auto& entry : streams)
            {
                if (parseOggComments(entry.second.packet, tags))
                {
                    return;
                }
            }
        }

        void readWav(std::ifstream& file, Tags& tags)
        {
            unsigned char header[12] = {};
            file.seekg(0);

            if (!file.read(reinterpret_cast<char*>(header), 12) ||
                std::string(reinterpret_cast<char*>(header), 4) != "RIFF" ||
                std::string(reinterpret_cast<char*>(header) + 8, 4) != "WAVE")
            {
                file.clear();
                return;
            }

            std::uint32_t byteRate = 0;
            std::uint32_t dataSize = 0;

            while (file)
            {
                unsigned char chunk[8] = {};

                if (!file.read(reinterpret_cast<char*>(chunk), 8))
                {
                    break;
                }

                const std::string id(reinterpret_cast<char*>(chunk), 4);
                const std::uint32_t size = littleEndian32(chunk + 4);
                const std::streamoff next = file.tellg() + static_cast<std::streamoff>(size + (size & 1));

                if (id == "fmt " && size >= 12)
                {
                    unsigned char format[12] = {};
                    file.read(reinterpret_cast<char*>(format), 12);
                    byteRate = littleEndian32(format + 8);
                }
                else if (id == "data")
                {
                    dataSize = size;
                }
                else if (id == "LIST" && size >= 4 && size <= 64 * 1024)
                {
                    std::string list(size, '\0');
                    file.read(&list[0], static_cast<std::streamsize>(size));

                    if (list.compare(0, 4, "INFO") == 0)
                    {
                        std::size_t position = 4;

                        while (position + 8 <= list.size())
                        {
                            const std::string key = list.substr(position, 4);
                            const std::uint32_t length = littleEndian32(reinterpret_cast<const unsigned char*>(list.data()) + position + 4);
                            position += 8;

                            if (position + length > list.size())
                            {
                                break;
                            }

                            const auto value = trim(list.substr(position, length).c_str());

                            if (key == "INAM" && tags.title.empty())
                            {
                                tags.title = value;
                            }
                            else if (key == "IART" && tags.artists.empty() && !value.empty())
                            {
                                tags.artists.push_back(value);
                            }
                            else if (key == "IPRD" && tags.album.empty())
                            {
                                tags.album = value;
                            }

                            position += length + (length & 1);
                        }
                    }
                }

                file.clear();
                file.seekg(next);
            }

            file.clear();

            if (byteRate > 0 && dataSize > 0)
            {
                tags.durationMs = static_cast<int>(static_cast<std::uint64_t>(dataSize) * 1000 / byteRate);
            }
        }

        std::string stripTrackNumber(const std::string& value)
        {
            std::size_t position = 0;

            while (position < value.size() && std::isdigit(static_cast<unsigned char>(value[position])))
            {
                ++position;
            }

            if (position == 0 || position > 3)
            {
                return value;
            }

            const auto mark = value.find_first_not_of(' ', position);
            const bool punctuated = mark != std::string::npos && std::string(".-_)").find(value[mark]) != std::string::npos;
            const bool padded = position > 1 && value[0] == '0';

            if (!punctuated && !padded)
            {
                return value;
            }

            const auto rest = value.find_first_not_of(" .-_)", position);

            if (rest == std::string::npos || rest == position)
            {
                return value;
            }

            return value.substr(rest);
        }

        std::uint64_t hashPath(const std::string& value)
        {
            std::uint64_t hash = 1469598103934665603ULL;

            for (unsigned char c : value)
            {
                hash ^= c;
                hash *= 1099511628211ULL;
            }

            return hash;
        }

        std::string joinArtists(const std::vector<std::string>& artists)
        {
            std::string result;

            for (const auto& artist : artists)
            {
                if (!result.empty())
                {
                    result += ", ";
                }

                result += artist;
            }

            return result;
        }
    }

    bool isSupportedAudioFile(const std::string& path)
    {
        const auto extension = lower(fromPath(toPath(path).extension()));
        return extension == ".mp3" || extension == ".flac" || extension == ".wav" ||
            extension == ".ogg" || extension == ".oga";
    }

    std::string localTrackUri(const std::string& path)
    {
        return URI_PREFIX + path;
    }

    bool isLocalTrackUri(const std::string& uri)
    {
        return uri.rfind(URI_PREFIX, 0) == 0;
    }

    std::string localTrackPath(const std::string& uri)
    {
        return isLocalTrackUri(uri) ? uri.substr(std::char_traits<char>::length(URI_PREFIX)) : uri;
    }

    SpotifyTrack makeLocalTrack(
        const std::string& path,
        const std::string& title,
        const std::string& artist,
        const std::string& album,
        int durationMs
    )
    {
        SpotifyTrack track;

        char id[32] = {};
        std::snprintf(id, sizeof(id), "local-%016llx", static_cast<unsigned long long>(hashPath(path)));

        track.id = id;
        track.uri = localTrackUri(path);
        track.name = toValidUtf8(trim(title));
        track.album = toValidUtf8(trim(album));
        track.durationMs = std::max(0, durationMs);

        std::size_t start = 0;
        const auto names = toValidUtf8(trim(artist));

        while (!names.empty() && start <= names.size())
        {
            auto end = names.find(", ", start);

            if (end == std::string::npos)
            {
                end = names.size();
            }

            const auto name = trim(names.substr(start, end - start));

            if (!name.empty())
            {
                track.artists.push_back(name);
            }

            start = end + 2;
        }

        track.artist = joinArtists(track.artists);

        if (track.name.empty())
        {
            track.name = toValidUtf8(stripTrackNumber(fromPath(toPath(path).stem())));
        }

        return track;
    }

    SpotifyTrack readLocalTrack(const std::string& path)
    {
        Tags tags;
        const auto filePath = toPath(path);
        const auto extension = lower(fromPath(filePath.extension()));

        std::ifstream file(filePath, std::ios::binary);

        if (file)
        {
            if (extension == ".mp3")
            {
                readId3v2(file, tags);
                readId3v1(file, tags);
            }
            else if (extension == ".flac")
            {
                if (!readFlac(file, tags))
                {
                    readId3v2(file, tags);
                }
            }
            else if (extension == ".ogg" || extension == ".oga")
            {
                readOgg(file, tags);
            }
            else if (extension == ".wav")
            {
                readWav(file, tags);
            }
        }

        if (tags.title.empty() || tags.artists.empty())
        {
            const auto stem = stripTrackNumber(fromPath(filePath.stem()));
            const auto separator = stem.find(" - ");

            if (separator != std::string::npos)
            {
                const auto left = trim(stem.substr(0, separator));
                const auto right = trim(stem.substr(separator + 3));
                const bool numbered = !left.empty() && std::all_of(left.begin(), left.end(), [](unsigned char c) { return std::isdigit(c); });

                if (!numbered && !left.empty() && !right.empty())
                {
                    if (tags.artists.empty())
                    {
                        tags.artists.push_back(left);
                    }

                    if (tags.title.empty())
                    {
                        tags.title = right;
                    }
                }
            }
        }

        if (tags.title.empty())
        {
            tags.title = stripTrackNumber(fromPath(filePath.stem()));
        }

        for (auto& artist : tags.artists)
        {
            artist = toValidUtf8(artist);
        }

        auto track = makeLocalTrack(path, tags.title, {}, tags.album, tags.durationMs);
        track.artists = tags.artists;
        track.artist = joinArtists(tags.artists);
        return track;
    }

    std::vector<SpotifyTrack> scanLocalFolder(const std::string& folder, bool recursive)
    {
        std::vector<SpotifyTrack> tracks;
        std::error_code error;
        const auto root = toPath(folder);

        if (!fs::is_directory(root, error))
        {
            return tracks;
        }

        std::vector<std::string> paths;

        auto consider = [&paths](const fs::directory_entry& entry)
        {
            std::error_code statusError;

            if (entry.is_regular_file(statusError))
            {
                const auto path = fromPath(entry.path());

                if (isSupportedAudioFile(path))
                {
                    paths.push_back(path);
                }
            }
        };

        const auto options = fs::directory_options::skip_permission_denied;

        if (recursive)
        {
            for (fs::recursive_directory_iterator it(root, options, error), end; !error && it != end; it.increment(error))
            {
                consider(*it);
            }
        }
        else
        {
            for (fs::directory_iterator it(root, options, error), end; !error && it != end; it.increment(error))
            {
                consider(*it);
            }
        }

        std::sort(paths.begin(), paths.end());
        tracks.reserve(paths.size());

        for (const auto& path : paths)
        {
            tracks.push_back(readLocalTrack(path));
        }

        return tracks;
    }

    bool matchesLocalFilter(const SpotifyTrack& track, const std::string& filter)
    {
        const auto path = toPath(localTrackPath(track.uri));
        const auto haystack = lower(track.name + " " + track.artist + " " + track.album + " " +
            fromPath(path.parent_path().filename()) + " " + fromPath(path.filename()));
        std::istringstream words(lower(filter));
        std::string word;
        bool any = false;

        while (words >> word)
        {
            any = true;

            if (haystack.find(word) == std::string::npos)
            {
                return false;
            }
        }

        return any;
    }

    std::string resolveLocalArtwork(
        const std::string& path,
        const std::string& cacheFolder,
        const std::string& key
    )
    {
        const auto filePath = toPath(path);
        std::error_code error;
        fs::path cache;

        if (!cacheFolder.empty() && !key.empty())
        {
            cache = toPath(cacheFolder);

            for (const char* extension : {".jpg", ".png"})
            {
                const auto cached = cache / toPath(key + extension);

                if (fs::is_regular_file(cached, error) && fs::file_size(cached, error) > 0)
                {
                    return fromPath(cached);
                }
            }
        }

        Picture best;
        const auto extension = lower(fromPath(filePath.extension()));

        {
            std::ifstream file(filePath, std::ios::binary);

            if (file)
            {
                if (extension == ".flac")
                {
                    readFlacPicture(file, best);
                }

                if (best.bytes.empty())
                {
                    readId3Picture(file, best);
                }
            }
        }

        if (!best.bytes.empty() && !cache.empty())
        {
            fs::create_directories(cache, error);

            const auto target = cache / toPath(key + imageExtension(best.bytes));
            auto temporary = target;
            temporary += ".tmp";

            {
                std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
                output.write(best.bytes.data(), static_cast<std::streamsize>(best.bytes.size()));

                if (!output)
                {
                    fs::remove(temporary, error);
                    return findFolderArtwork(filePath.parent_path());
                }
            }

            fs::rename(temporary, target, error);

            if (!error)
            {
                return fromPath(target);
            }

            fs::remove(temporary, error);
        }

        return findFolderArtwork(filePath.parent_path());
    }
}
