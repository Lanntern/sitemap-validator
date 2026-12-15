#pragma once
#include "archive.hpp"
#include "win_process.hpp"

namespace desktop::report_files {
namespace fs=std::filesystem;
inline std::wstring import_file(const fs::path& data,const fs::path& reports,const fs::path& file) {
    const auto json=archive::bytes(file,archive::limit);
    Json::CharReaderBuilder builder;
    builder["rejectDupKeys"]=true;
    builder["failIfExtra"]=true;
    std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    Value report;
    string errors;
    if (!reader->parse(json.data(),json.data()+json.size(),&report,&errors))
        throw std::runtime_error("The report contains invalid JSON.");
    if (!report["schema_version"].isInt() || !report["target"].isString() ||
        !parse_url(report["target"].asString()) || !report["findings"].isArray())
        throw std::runtime_error("Choose a Site Audit report or its JSON export.");
    const auto parsed=report_from_json(report);
    (void)parsed;
    auto work=win::temporary_directory(data/"pending");
    try {
        write_json_atomic(work/"report.json",report);
        SYSTEMTIME now{};
        GetSystemTime(&now);
        wchar_t stamp[48]{};
        swprintf_s(stamp,L"%04u-%02u-%02u %02u:%02u",static_cast<unsigned>(now.wYear),
            static_cast<unsigned>(now.wMonth),static_cast<unsigned>(now.wDay),
            static_cast<unsigned>(now.wHour),static_cast<unsigned>(now.wMinute));
        FILETIME precision{};
        GetSystemTimePreciseAsFileTime(&precision);
        Value metadata;
        metadata["created"]=win::utf8(stamp);
        metadata["started_ticks"]=static_cast<Json::UInt64>((static_cast<std::uint64_t>(precision.dwHighDateTime)<<32)|precision.dwLowDateTime);
        metadata["target"]=report["target"];
        metadata["findings"]=report["findings"].size();
        metadata["summary"]=report["summary"];
        metadata["coverage_complete"]=report["coverage_complete"];
        metadata["imported"]=true;
        archive::seal(work,{});
        write_json_atomic(work/"scan.json",metadata);
        auto id=work.filename().wstring();
        fs::rename(work,reports/id);
        return id;
    } catch (...) {
        std::error_code ec;
        fs::remove_all(work,ec);
        throw;
    }
}
}
