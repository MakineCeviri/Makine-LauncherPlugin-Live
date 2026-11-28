// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Makine Çeviri. Commons Clause applies — see LICENSE.

#pragma once

// The plugin's own log on disk (<dataDir>\logs\makine-live.log), so the support log the team asks for
// still holds the session where the problem happened after the player restarted Makine. Past
// `maxBytes` the file becomes makine-live.1.log (the one before goes) and a new one starts.
// Not thread-safe: the engine writes under its log mutex.

#include <cstddef>
#include <cstdio>
#include <string>

namespace live {

class LogFile {
public:
    explicit LogFile(size_t maxBytes = 4u << 20) : m_maxBytes(maxBytes) {}
    ~LogFile();
    LogFile(const LogFile&) = delete;
    LogFile& operator=(const LogFile&) = delete;

    /// Opens (creates) <dir>\makine-live.log for appending. false: the log stays in memory only.
    bool open(const std::wstring& dir);
    bool isOpen() const { return m_file != nullptr; }
    /// One line as it is (with its "\n"); flushed at once, a crash keeps it.
    void write(const std::string& line);
    /// The end of the log across both files, oldest first, cut at a line start: at most `maxBytes`.
    std::string tail(size_t maxBytes) const;

private:
    void rotate();

    size_t m_maxBytes;
    std::wstring m_path, m_prevPath;
    std::FILE* m_file = nullptr;
    size_t m_size = 0;
};

} // namespace live
