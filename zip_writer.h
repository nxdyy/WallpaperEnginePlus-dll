#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

// 极简 ZIP 写入器：只使用 store（不压缩），足够手机端 ZipInputStream 解压。
class ZipWriter
{
public:
    ZipWriter() = default;
    ~ZipWriter();

    ZipWriter(const ZipWriter&) = delete;
    ZipWriter& operator=(const ZipWriter&) = delete;

    bool Open(const std::filesystem::path& archivePath);
    bool AddFile(const std::filesystem::path& sourcePath, const std::string& archiveName);
    bool Close();

private:
    struct CentralRecord
    {
        std::string name;
        uint32_t crc = 0;
        uint32_t size = 0;
        uint32_t localOffset = 0;
    };

    std::ofstream m_out;
    std::vector<CentralRecord> m_records;
    bool m_open = false;
};
