// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Makine Çeviri. Commons Clause applies — see LICENSE.

#include "log_file.h"

#include "winutil.h"

#include <windows.h>

#include <algorithm>

namespace live {

namespace {

// The last `maxBytes` of a file, from the first line start inside them
std::string fileTail(const std::wstring& path, size_t maxBytes)
{
    if (!maxBytes) return {};
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::string out;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(h, &size) && size.QuadPart > 0) {
        const uint64_t total = static_cast<uint64_t>(size.QuadPart);
        const uint64_t take = std::min<uint64_t>(total, maxBytes);
        LARGE_INTEGER at{};
        at.QuadPart = static_cast<LONGLONG>(total - take);
        out.resize(static_cast<size_t>(take));
        DWORD got = 0;
        if (SetFilePointerEx(h, at, nullptr, FILE_BEGIN) && ReadFile(h, out.data(), static_cast<DWORD>(take), &got, nullptr))
            out.resize(got);
        else
            out.clear();
        if (take < total) {   // started inside a line: from the next one
            const size_t nl = out.find('\n');
            out.erase(0, nl == std::string::npos ? out.size() : nl + 1);
        }
    }
    CloseHandle(h);
    return out;
}

} // namespace

LogFile::~LogFile()
{
    if (m_file) std::fclose(m_file);
}

bool LogFile::open(const std::wstring& dir)
{
    if (m_file) return true;
    const std::wstring base = win::withoutTrailingSlash(dir);
    CreateDirectoryW(base.c_str(), nullptr);
    m_path = base + L"\\makine-live.log";
    m_prevPath = base + L"\\makine-live.1.log";
    m_file = _wfopen(m_path.c_str(), L"ab");
    if (!m_file) return false;
    std::fseek(m_file, 0, SEEK_END);
    const long at = std::ftell(m_file);
    m_size = at > 0 ? static_cast<size_t>(at) : 0;
    if (m_size >= m_maxBytes) rotate();
    return m_file != nullptr;
}

void LogFile::write(const std::string& line)
{
    if (!m_file) return;
    if (m_size + line.size() > m_maxBytes && m_size > 0) rotate();
    if (!m_file) return;
    std::fwrite(line.data(), 1, line.size(), m_file);
    std::fflush(m_file);
    m_size += line.size();
}

std::string LogFile::tail(size_t maxBytes) const
{
    if (m_path.empty()) return {};
    if (m_file) std::fflush(m_file);
    std::string cur = fileTail(m_path, maxBytes);
    if (cur.size() >= maxBytes) return cur;
    return fileTail(m_prevPath, maxBytes - cur.size()) + cur;
}

void LogFile::rotate()
{
    std::fclose(m_file);
    m_file = nullptr;
    MoveFileExW(m_path.c_str(), m_prevPath.c_str(), MOVEFILE_REPLACE_EXISTING);
    // A file that could not move (open in an editor) is appended to and tried again another maxBytes later
    m_file = _wfopen(m_path.c_str(), L"ab");
    m_size = 0;
}

} // namespace live
