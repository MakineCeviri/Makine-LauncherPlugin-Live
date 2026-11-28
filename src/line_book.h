// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Makine Çeviri. Commons Clause applies — see LICENSE.

#pragma once

// The reading loop's bookkeeping per line id (LineTracker ids only grow): the last dispatch of a line
// (a grown reading supersedes the job of the shorter one) and when its source left the screen (a job
// that starts too late is not sent). Bounded: past `cap` lines the oldest ids go.
//
// Ordered by id on purpose. It was an unordered_map trimmed with erase(begin()), and libstdc++ puts a
// node that lands in an empty bucket at the front of its list: begin() was the line just added, so past
// 400 lines every new line erased its own dispatch and its job dropped itself as superseded. Translations
// stopped after ~450 lines of a session.

#include <map>
#include <optional>

namespace live {

class LineBook {
public:
    explicit LineBook(size_t cap = 400) : m_cap(cap) {}

    /// A new reading of `id` goes out: its sequence number (the job carries it).
    int dispatch(int id)
    {
        const int seq = ++m_seq[id];
        trim(m_seq, id);
        return seq;
    }
    /// The job with `seq` is still the latest reading of `id`. A forgotten id is no current job.
    bool current(int id, int seq) const
    {
        const auto it = m_seq.find(id);
        return it != m_seq.end() && it->second == seq;
    }
    void gone(int id, double t)
    {
        m_gone[id] = t;
        trim(m_gone, id);
    }
    std::optional<double> goneAt(int id) const
    {
        const auto it = m_gone.find(id);
        return it == m_gone.end() ? std::nullopt : std::optional<double>(it->second);
    }
    size_t size() const { return m_seq.size(); }

private:
    template <typename M>
    void trim(M& m, int keep) const
    {
        while (m.size() > m_cap && m.begin()->first != keep) m.erase(m.begin());
    }

    size_t m_cap;
    std::map<int, int> m_seq;
    std::map<int, double> m_gone;
};

} // namespace live
