#include "Archive.hpp"

#include <bzlib.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <system_error>
#include <vector>

extern "C" void bz_internal_error(int)
{
}

namespace blitzdj
{
    namespace
    {
        namespace fs = std::filesystem;

        constexpr std::size_t BLOCK = 512;

        std::uint64_t parseOctal(const char* data, std::size_t length)
        {
            std::uint64_t value = 0;

            for (std::size_t i = 0; i < length; ++i)
            {
                const char c = data[i];

                if (c >= '0' && c <= '7')
                {
                    value = value * 8 + static_cast<std::uint64_t>(c - '0');
                }
                else if (c != ' ' && value != 0)
                {
                    break;
                }
            }

            return value;
        }

        std::string field(const char* data, std::size_t length)
        {
            std::size_t size = 0;

            while (size < length && data[size] != '\0')
            {
                ++size;
            }

            return std::string(data, size);
        }

        bool safeRelative(const std::string& name)
        {
            if (name.empty() || name.front() == '/' || name.find('\\') != std::string::npos || name.find(':') != std::string::npos)
            {
                return false;
            }

            const fs::path path(name);

            for (const auto& part : path)
            {
                if (part == "..")
                {
                    return false;
                }
            }

            return true;
        }

        class TarWriter
        {
        public:
            explicit TarWriter(fs::path root)
                : root_(std::move(root))
            {
            }

            bool feed(const char* data, std::size_t size, std::string& error)
            {
                std::size_t offset = 0;

                while (offset < size)
                {
                    if (remaining_ > 0)
                    {
                        const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining_, size - offset));

                        if (capturing_)
                        {
                            captured_.append(data + offset, take);
                        }
                        else if (file_)
                        {
                            file_.write(data + offset, static_cast<std::streamsize>(take));

                            if (!file_)
                            {
                                error = "Could not write the voice files.";
                                return false;
                            }
                        }

                        remaining_ -= take;
                        offset += take;

                        if (remaining_ == 0)
                        {
                            finishEntry();
                        }

                        continue;
                    }

                    if (padding_ > 0)
                    {
                        const auto take = std::min(padding_, size - offset);
                        padding_ -= take;
                        offset += take;
                        continue;
                    }

                    const auto take = std::min(BLOCK - header_.size(), size - offset);
                    header_.append(data + offset, take);
                    offset += take;

                    if (header_.size() == BLOCK)
                    {
                        if (!startEntry(error))
                        {
                            return false;
                        }

                        header_.clear();
                    }
                }

                return true;
            }

            bool finished() const
            {
                return ended_;
            }

            std::size_t files() const
            {
                return files_;
            }

        private:
            bool startEntry(std::string& error)
            {
                if (ended_)
                {
                    return true;
                }

                if (std::all_of(header_.begin(), header_.end(), [](char c) { return c == '\0'; }))
                {
                    ended_ = true;
                    return true;
                }

                const char* block = header_.data();
                const std::uint64_t size = parseOctal(block + 124, 12);
                const char type = block[156];

                std::string name = longName_.empty() ? field(block, 100) : longName_;
                longName_.clear();

                const std::string magic = field(block + 257, 6);

                if (magic.rfind("ustar", 0) == 0 && name.size() < 100)
                {
                    const auto prefix = field(block + 345, 155);

                    if (!prefix.empty())
                    {
                        name = prefix + "/" + name;
                    }
                }

                while (name.rfind("./", 0) == 0)
                {
                    name.erase(0, 2);
                }

                remaining_ = size;
                padding_ = static_cast<std::size_t>((BLOCK - size % BLOCK) % BLOCK);
                capturing_ = false;

                if (type == 'L')
                {
                    capturing_ = true;
                    captured_.clear();
                    pendingLongName_ = true;
                }
                else if (type == '0' || type == '\0' || type == '5')
                {
                    if (name.empty() || name == ".")
                    {
                        return true;
                    }

                    if (!safeRelative(name))
                    {
                        error = "The voice archive has an unsafe path.";
                        return false;
                    }

                    std::error_code fileError;
                    const auto target = root_ / fs::u8path(name);

                    if (type == '5')
                    {
                        fs::create_directories(target, fileError);
                    }
                    else
                    {
                        fs::create_directories(target.parent_path(), fileError);
                        file_.open(target, std::ios::binary | std::ios::trunc);

                        if (!file_)
                        {
                            error = "Could not write the voice files.";
                            return false;
                        }

                        ++files_;
                    }
                }

                if (remaining_ == 0)
                {
                    finishEntry();
                }

                return true;
            }

            void finishEntry()
            {
                if (file_.is_open())
                {
                    file_.close();
                }

                if (capturing_ && pendingLongName_)
                {
                    longName_ = field(captured_.data(), captured_.size());
                    pendingLongName_ = false;
                }

                capturing_ = false;
                captured_.clear();
            }

            fs::path root_;
            std::string header_;
            std::string captured_;
            std::string longName_;
            std::ofstream file_;
            std::uint64_t remaining_ = 0;
            std::size_t padding_ = 0;
            std::size_t files_ = 0;
            bool capturing_ = false;
            bool pendingLongName_ = false;
            bool ended_ = false;
        };

        struct StreamGuard
        {
            bz_stream* stream;

            ~StreamGuard()
            {
                BZ2_bzDecompressEnd(stream);
            }
        };
    }

    bool extractTarBz2(const std::string& archive, const std::string& destination, std::string& error)
    {
        bz_stream stream{};

        if (BZ2_bzDecompressInit(&stream, 0, 0) != BZ_OK)
        {
            error = "Could not start decompressing the voice.";
            return false;
        }

        StreamGuard guard{&stream};
        TarWriter writer(fs::u8path(destination));
        std::vector<char> output(256 * 1024);

        stream.next_in = const_cast<char*>(archive.data());
        stream.avail_in = static_cast<unsigned int>(archive.size());

        while (true)
        {
            stream.next_out = output.data();
            stream.avail_out = static_cast<unsigned int>(output.size());

            const int status = BZ2_bzDecompress(&stream);

            if (status != BZ_OK && status != BZ_STREAM_END)
            {
                error = "The voice download is damaged.";
                return false;
            }

            const auto produced = output.size() - stream.avail_out;

            if (produced > 0 && !writer.feed(output.data(), produced, error))
            {
                return false;
            }

            if (status == BZ_STREAM_END)
            {
                break;
            }

            if (stream.avail_in == 0 && produced == 0)
            {
                error = "The voice download is incomplete.";
                return false;
            }
        }

        if (writer.files() == 0)
        {
            error = "The voice archive is empty.";
            return false;
        }

        return true;
    }
}
