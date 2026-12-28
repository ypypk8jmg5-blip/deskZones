#pragma once
// 원격 구역에서 어떤 파일이 아직 올리지 않은 수정본인지 판단하기 위한 기록. Windows 와 무관해 따로 시험한다.
#include "sftp.h"

#include <cstdio>
#include <map>
#include <string>

struct FileRecord {
    sftp::Version server;   // 마지막으로 본 서버 파일
    sftp::Version content;  // 사용자가 실제로 받은(또는 올린) 내용의 버전. exists 가 false 면 받은 적 없음
    uint64_t size = 0;      // 위 내용일 때 PC 쪽 파일의 크기와 수정 시각
    int64_t written = 0;
    bool marked = false;    // Windows 에 '동기화됨'으로 표시했는지

    // 사용자가 고친 바탕이 된 버전. 이것과 서버가 다르면 충돌이다.
    const sftp::Version& Expected() const { return content.exists ? content : server; }
};
using Journal = std::map<std::string, FileRecord>;  // 구역 폴더 기준 상대 경로('/' 구분) → 기록

// 아직 서버에 없는 내용이 들어 있는지. 확실하지 않으면 true 로 답해 지우지 않게 한다.
inline bool IsDirty(const FileRecord* rec, bool inSync, uint64_t size, int64_t written) {
    if (!rec) return !inSync;
    return size != rec->size || written != rec->written || (rec->marked && !inSync);
}

// 편집 프로그램이 저장하는 동안 잠깐 만드는 파일은 올리지 않는다.
inline bool IsScratchName(const std::string& name) {
    auto starts = [&](const char* s) { return name.rfind(s, 0) == 0; };
    auto ends = [&](const std::string& s) {
        if (name.size() < s.size()) return false;
        for (size_t i = 0; i < s.size(); ++i) {
            char c = name[name.size() - s.size() + i];
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
            if (c != s[i]) return false;
        }
        return true;
    };
    return name.empty() || starts("~$") || starts("~WR") || starts(".~") || starts(sftp::kTempPrefix) || name.back() == '~' ||
           ends(".tmp") || ends(".swp") || ends(".swx") || ends(".crswap") || name == "desktop.ini" || name == "Thumbs.db";
}

inline std::string WriteJournal(const Journal& j) {
    std::string out = "DeskZones 1\n";
    for (const auto& item : j) {
        const FileRecord& r = item.second;
        char line[200];
        std::snprintf(line, sizeof(line), "%d %llu %u %d %llu %u %llu %lld %d ", r.server.exists,
                      static_cast<unsigned long long>(r.server.size), r.server.mtime, r.content.exists,
                      static_cast<unsigned long long>(r.content.size), r.content.mtime,
                      static_cast<unsigned long long>(r.size), static_cast<long long>(r.written), r.marked);
        out += line + item.first + "\n";
    }
    return out;
}

// 손상된 줄은 버린다. 기록이 없는 수정본은 새 파일로 다뤄지므로 서버 파일을 말없이 덮어쓰지 않는다.
inline Journal ReadJournal(const std::string& text) {
    Journal j;
    size_t at = text.find('\n');
    if (at == std::string::npos || text.compare(0, at, "DeskZones 1") != 0) return j;
    for (++at; at < text.size();) {
        const size_t end = text.find('\n', at);
        if (end == std::string::npos) break;
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        FileRecord r;
        int a = 0, b = 0, m = 0, used = 0;
        unsigned long long s1 = 0, s2 = 0, s3 = 0;
        unsigned t1 = 0, t2 = 0;
        long long w = 0;
        if (std::sscanf(line.c_str(), "%d %llu %u %d %llu %u %llu %lld %d%n", &a, &s1, &t1, &b, &s2, &t2, &s3, &w, &m, &used) != 9 ||
            static_cast<size_t>(used) + 1 >= line.size() || line[static_cast<size_t>(used)] != ' ')
            continue;
        r.server.exists = a != 0;
        r.server.size = s1;
        r.server.mtime = t1;
        r.content.exists = b != 0;
        r.content.size = s2;
        r.content.mtime = t2;
        r.size = s3;
        r.written = w;
        r.marked = m != 0;
        j[line.substr(static_cast<size_t>(used) + 1)] = r;
    }
    return j;
}
