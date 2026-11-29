#include "pch.h"
#include "zip_writer.h"

#include <ctime>
#include <cstring>

namespace
{
    uint32_t* GetCrcTable()
    {
        static uint32_t table[256] = {};
        static bool initialized = false;
        if (!initialized)
        {
            for (uint32_t i = 0; i < 256; ++i)
            {
                uint32_t c = i;
                for (int j = 0; j < 8; ++j)
                {
                    c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                }
                table[i] = c;
            }
            initialized = true;
        }
        return table;
    }

    uint32_t UpdateCrc(uint32_t crc, const void* data, size_t size)
    {
        const auto* bytes = static_cast<const uint8_t*>(data);
        const uint32_t* table = GetCrcTable();
        for (size_t i = 0; i < size; ++i)
        {
            crc = table[(crc ^ bytes[i]) & 0xFF] ^ (crc >> 8);
        }
        return crc;
    }

    void GetDosTimeDate(uint16_t& dosTime, uint16_t& dosDate)
    {
        const std::time_t now = std::time(nullptr);
        std::tm local{};
#if defined(_MSC_VER)
        localtime_s(&local, &now);
#else
        localtime_r(&now, &local);
#endif
        dosTime = static_cast<uint16_t>((local.tm_hour << 11) | (local.tm_min << 5) | (local.tm_sec / 2));
        dosDate = static_cast<uint16_t>(((local.tm_year + 1900 - 1980) << 9) | ((local.tm_mon + 1) << 5) | local.tm_mday);
    }
}

ZipWriter::~ZipWriter()
{
    if (m_open)
    {
        m_out.close();
    }
}

bool ZipWriter::Open(const std::filesystem::path& archivePath)
{
    if (m_open)
    {
        return false;
    }

    m_out.open(archivePath, std::ios::binary | std::ios::trunc);
    if (!m_out)
    {
        return false;
    }

    m_open = true;
    m_records.clear();
    return true;
}

bool ZipWriter::AddFile(const std::filesystem::path& sourcePath, const std::string& archiveName)
{
    if (!m_open || archiveName.empty() || archiveName.size() > 0xFFFF)
    {
        return false;
    }

    std::error_code ec;
    const uint64_t sourceSize = std::filesystem::file_size(sourcePath, ec);
    if (ec || sourceSize > 0xFFFFFFFFull)
    {
        return false;
    }

    std::ifstream in(sourcePath, std::ios::binary);
    if (!in)
    {
        return false;
    }

    const uint64_t localOffset = static_cast<uint64_t>(m_out.tellp());
    if (localOffset > 0xFFFFFFFFull)
    {
        return false;
    }

    uint16_t dosTime = 0;
    uint16_t dosDate = 0;
    GetDosTimeDate(dosTime, dosDate);

    const auto writeU16 = [this](uint16_t value)
    {
        m_out.write(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    const auto writeU32 = [this](uint32_t value)
    {
        m_out.write(reinterpret_cast<const char*>(&value), sizeof(value));
    };

    // 本地文件头，CRC/大小先写 0，数据写完后回填
    writeU32(0x04034B50);
    writeU16(20);
    writeU16(0x0800); // UTF-8 文件名
    writeU16(0);      // store
    writeU16(dosTime);
    writeU16(dosDate);
    writeU32(0);
    writeU32(0);
    writeU32(0);
    writeU16(static_cast<uint16_t>(archiveName.size()));
    writeU16(0);
    m_out.write(archiveName.data(), static_cast<std::streamsize>(archiveName.size()));

    uint32_t crc = 0xFFFFFFFFu;
    uint64_t written = 0;
    char buffer[64 * 1024];
    while (in)
    {
        in.read(buffer, sizeof(buffer));
        const std::streamsize count = in.gcount();
        if (count <= 0)
        {
            break;
        }

        crc = UpdateCrc(crc, buffer, static_cast<size_t>(count));
        m_out.write(buffer, count);
        written += static_cast<uint64_t>(count);
    }
    crc ^= 0xFFFFFFFFu;

    if (!m_out || written != sourceSize)
    {
        return false;
    }

    const std::streampos endPos = m_out.tellp();
    m_out.seekp(static_cast<std::streamoff>(localOffset) + 14, std::ios::beg);
    writeU32(crc);
    writeU32(static_cast<uint32_t>(written));
    writeU32(static_cast<uint32_t>(written));
    m_out.seekp(endPos);

    m_records.push_back({ archiveName, crc, static_cast<uint32_t>(written), static_cast<uint32_t>(localOffset) });
    return m_out.good();
}

bool ZipWriter::Close()
{
    if (!m_open)
    {
        return false;
    }

    const uint64_t centralStart = static_cast<uint64_t>(m_out.tellp());
    uint16_t dosTime = 0;
    uint16_t dosDate = 0;
    GetDosTimeDate(dosTime, dosDate);

    const auto writeU16 = [this](uint16_t value)
    {
        m_out.write(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    const auto writeU32 = [this](uint32_t value)
    {
        m_out.write(reinterpret_cast<const char*>(&value), sizeof(value));
    };

    for (const CentralRecord& record : m_records)
    {
        writeU32(0x02014B50);
        writeU16(20);
        writeU16(20);
        writeU16(0x0800);
        writeU16(0);
        writeU16(dosTime);
        writeU16(dosDate);
        writeU32(record.crc);
        writeU32(record.size);
        writeU32(record.size);
        writeU16(static_cast<uint16_t>(record.name.size()));
        writeU16(0);
        writeU16(0);
        writeU16(0);
        writeU16(0);
        writeU32(0);
        writeU32(record.localOffset);
        m_out.write(record.name.data(), static_cast<std::streamsize>(record.name.size()));
    }

    const uint64_t centralEnd = static_cast<uint64_t>(m_out.tellp());
    const uint64_t centralSize = centralEnd - centralStart;
    if (m_records.size() > 0xFFFF || centralStart > 0xFFFFFFFFull || centralSize > 0xFFFFFFFFull)
    {
        m_out.close();
        m_open = false;
        return false;
    }

    writeU32(0x06054B50);
    writeU16(0);
    writeU16(0);
    writeU16(static_cast<uint16_t>(m_records.size()));
    writeU16(static_cast<uint16_t>(m_records.size()));
    writeU32(static_cast<uint32_t>(centralSize));
    writeU32(static_cast<uint32_t>(centralStart));
    writeU16(0);

    const bool ok = m_out.good();
    m_out.flush();
    m_out.close();
    m_open = false;
    m_records.clear();
    return ok;
}
