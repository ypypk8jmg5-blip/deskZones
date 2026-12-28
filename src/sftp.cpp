// SFTP 버전 3 구현. 서버가 보낸 길이와 값은 믿지 않고 모두 검사하며, 어긋나면 연결을 끊은 것으로 처리한다.
// Windows 에 기대지 않으므로 Mac 과 Linux 에서 실제 sftp-server 로 시험할 수 있다(tests/run.sh).
#include "sftp.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>

namespace sftp {
namespace {
enum : uint8_t {
    INIT = 1, VERSION = 2, OPEN = 3, CLOSE = 4, READ = 5, WRITE = 6, FSETSTAT = 10, OPENDIR = 11, READDIR = 12,
    REMOVE = 13, MKDIR = 14, REALPATH = 16, STAT = 17, RENAME = 18, STATUS = 101, HANDLE = 102, DATA = 103,
    NAME = 104, ATTRS = 105, EXTENDED = 200
};
constexpr uint32_t kMaxPacket = 1024 * 1024;   // 비정상적으로 큰 응답은 거부한다.
constexpr size_t kMaxEntries = 100000;
constexpr uint32_t kChunk = 32 * 1024;
constexpr size_t kWindow = 32;                 // 동시에 보내 두는 읽기 요청 수

void Put32(std::string& s, uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) s += static_cast<char>((v >> shift) & 0xFF);
}
void Put64(std::string& s, uint64_t v) {
    Put32(s, static_cast<uint32_t>(v >> 32));
    Put32(s, static_cast<uint32_t>(v));
}
void PutStr(std::string& s, const std::string& v) {
    Put32(s, static_cast<uint32_t>(v.size()));
    s += v;
}

// 범위를 벗어나면 ok 가 false 로 남는다. 서버 응답을 신뢰하지 않는다.
struct Reader {
    const uint8_t* p;
    size_t left;
    bool ok = true;

    explicit Reader(const std::vector<uint8_t>& v) : p(v.data()), left(v.size()) {}
    uint32_t U32() {
        if (left < 4) {
            ok = false;
            left = 0;
            return 0;
        }
        const uint32_t v = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
        p += 4;
        left -= 4;
        return v;
    }
    uint64_t U64() {
        const uint64_t hi = U32();
        return (hi << 32) | U32();
    }
    std::string Str() {
        const uint32_t n = U32();
        if (!ok || n > left) {
            ok = false;
            left = 0;
            return {};
        }
        std::string s(reinterpret_cast<const char*>(p), n);
        p += n;
        left -= n;
        return s;
    }
    void Attrs(Entry& e) {
        const uint32_t flags = U32();
        if (flags & 1) e.size = U64();
        if (flags & 2) {
            e.uid = U32();
            e.gid = U32();
        }
        if (flags & 4) {
            const uint32_t bits = U32();
            const uint32_t type = bits & 0170000;
            e.mode = bits & 07777;
            e.dir = type == 0040000;
            e.link = type == 0120000;
        }
        if (flags & 8) {
            U32();
            e.mtime = U32();
        }
        if (flags & 0x80000000u)
            for (uint32_t n = U32(); ok && n; --n) {
                Str();
                Str();
            }
    }
};

Result FromStatus(uint32_t code) {
    switch (code) {
    case 0: return Result::Ok;
    case 2: return Result::NotFound;
    case 3: return Result::Denied;
    case 6:
    case 7: return Result::Broken;
    default: return Result::Failed;
    }
}
}  // namespace

bool Client::Send(uint8_t type, uint32_t id, const std::string& payload) {
    std::string s;
    Put32(s, static_cast<uint32_t>(payload.size() + 5));
    s += static_cast<char>(type);
    Put32(s, id);
    s += payload;
    return pipe_.Write(s.data(), s.size());
}

bool Client::Receive(Packet& p, bool hasId) {
    uint8_t head[4];
    if (!pipe_.Read(head, 4)) return false;
    uint32_t n = (uint32_t(head[0]) << 24) | (uint32_t(head[1]) << 16) | (uint32_t(head[2]) << 8) | head[3];
    const uint32_t fixed = hasId ? 5 : 1;
    if (n < fixed || n > kMaxPacket || !pipe_.Read(&p.type, 1)) return false;
    if (hasId) {
        if (!pipe_.Read(head, 4)) return false;
        p.id = (uint32_t(head[0]) << 24) | (uint32_t(head[1]) << 16) | (uint32_t(head[2]) << 8) | head[3];
    }
    p.body.resize(n - fixed);
    return p.body.empty() || pipe_.Read(p.body.data(), p.body.size());
}

Result Client::Call(uint8_t type, const std::string& payload, uint8_t expected, Packet& reply) {
    const uint32_t id = next_++;
    if (!Send(type, id, payload) || !Receive(reply) || reply.id != id) return Result::Broken;
    if (reply.type == expected) return Result::Ok;
    if (reply.type != STATUS) return Result::Broken;
    Reader r(reply.body);
    const uint32_t code = r.U32();
    if (!r.ok) return Result::Broken;
    // 자료를 기대했는데 "성공" 상태만 온 것은 규약 위반이다.
    return code == 0 ? Result::Broken : FromStatus(code);
}

Result Client::Start() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    Packet p;
    if (!Send(INIT, 3, "") || !Receive(p, false) || p.type != VERSION) return Result::Broken;
    Reader r(p.body);
    const uint32_t version = r.U32();
    if (!r.ok || version < 3) return Result::Broken;
    while (r.left) {
        const std::string name = r.Str();
        r.Str();  // 확장의 버전
        if (!r.ok) return Result::Broken;
        if (name == "posix-rename@openssh.com") posixRename_ = true;
    }
    return Result::Ok;
}

Result Client::RealPath(const std::string& path, std::string& out) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string s;
    PutStr(s, path);
    Packet p;
    const Result res = Call(REALPATH, s, NAME, p);
    if (res != Result::Ok) return res;
    Reader r(p.body);
    const uint32_t count = r.U32();
    out = r.Str();
    return r.ok && count >= 1 && !out.empty() ? Result::Ok : Result::Broken;
}

Result Client::Stat(const std::string& path, Entry& out) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string s;
    PutStr(s, path);
    Packet p;
    const Result res = Call(STAT, s, ATTRS, p);
    if (res != Result::Ok) return res;
    Reader r(p.body);
    out.dir = out.link = false;
    r.Attrs(out);
    return r.ok ? Result::Ok : Result::Broken;
}

Result Client::List(const std::string& path, std::vector<Entry>& out) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    out.clear();
    std::string s;
    PutStr(s, path);
    Packet p;
    Result res = Call(OPENDIR, s, HANDLE, p);
    if (res != Result::Ok) return res;
    Reader hr(p.body);
    const std::string handle = hr.Str();
    if (!hr.ok) return Result::Broken;
    s.clear();
    PutStr(s, handle);
    for (;;) {
        const uint32_t id = next_++;
        if (!Send(READDIR, id, s) || !Receive(p) || p.id != id) return Result::Broken;
        Reader r(p.body);
        if (p.type == STATUS) {
            const uint32_t code = r.U32();
            res = !r.ok ? Result::Broken : code == 1 ? Result::Ok : FromStatus(code);  // 1 = 끝
            break;
        }
        if (p.type != NAME) return Result::Broken;
        const uint32_t count = r.U32();
        for (uint32_t i = 0; i < count; ++i) {
            Entry e;
            e.name = r.Str();
            r.Str();  // ls -l 형식의 설명
            r.Attrs(e);
            if (!r.ok) return Result::Broken;
            if (e.name != "." && e.name != "..") out.push_back(e);
        }
        if (out.size() > kMaxEntries) {
            res = Result::Failed;
            break;
        }
    }
    if (res == Result::Broken) return res;
    const Result closed = Close(handle);
    if (closed == Result::Broken) return closed;
    // 링크는 가리키는 대상의 종류와 크기로 바꾼다. 끊어진 링크는 link 로 남는다.
    if (res == Result::Ok)
        for (Entry& e : out)
            if (e.link) {
                Entry t;
                const Result st = Stat(path + (path.empty() || path.back() != '/' ? "/" : "") + e.name, t);
                if (st == Result::Broken) return st;
                if (st != Result::Ok) continue;
                e.dir = t.dir;
                e.size = t.size;
                e.mtime = t.mtime;
                e.mode = t.mode;
                e.link = false;
            }
    return res;
}

Result Client::Open(const std::string& path, std::string& handle) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string s;
    PutStr(s, path);
    Put32(s, 1);  // 읽기 전용
    Put32(s, 0);
    Packet p;
    const Result res = Call(OPEN, s, HANDLE, p);
    if (res != Result::Ok) return res;
    Reader r(p.body);
    handle = r.Str();
    return r.ok ? Result::Ok : Result::Broken;
}

Result Client::Read(const std::string& handle, uint64_t offset, uint8_t* data, size_t size, size_t& got) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    struct Request {
        size_t at;
        uint32_t len;
    };
    std::map<uint32_t, Request> waiting;
    size_t sent = 0, end = size;  // end: 파일 끝을 만나면 줄어든다.
    Result res = Result::Ok;
    auto request = [&](size_t at, uint32_t len) {
        std::string s;
        PutStr(s, handle);
        Put64(s, offset + at);
        Put32(s, len);
        const uint32_t id = next_++;
        waiting[id] = {at, len};
        return Send(READ, id, s);
    };
    got = 0;
    // 오류가 나도 이미 보낸 요청의 응답은 모두 받아야 다음 명령과 섞이지 않는다.
    while (!waiting.empty() || (res == Result::Ok && sent < end)) {
        while (res == Result::Ok && sent < end && waiting.size() < kWindow) {
            const auto len = static_cast<uint32_t>(std::min<size_t>(kChunk, end - sent));
            if (!request(sent, len)) return Result::Broken;
            sent += len;
        }
        Packet p;
        if (!Receive(p)) return Result::Broken;
        const auto it = waiting.find(p.id);
        if (it == waiting.end()) return Result::Broken;
        const Request q = it->second;
        waiting.erase(it);
        Reader r(p.body);
        if (p.type == STATUS) {
            const uint32_t code = r.U32();
            if (!r.ok) return Result::Broken;
            if (code == 1) end = std::min(end, q.at);
            else if (res == Result::Ok) res = code == 0 ? Result::Failed : FromStatus(code);
            continue;
        }
        if (p.type != DATA) return Result::Broken;
        const uint32_t n = r.U32();
        if (!r.ok || n > r.left || n > q.len || n == 0) return Result::Broken;
        std::memcpy(data + q.at, r.p, n);
        // 서버가 요청보다 적게 준 경우 나머지를 다시 요청한다.
        if (n < q.len && res == Result::Ok && q.at + n < end && !request(q.at + n, q.len - n)) return Result::Broken;
    }
    if (res == Result::Ok) got = end;
    return res;
}

Result Client::Command(uint8_t type, const std::string& payload) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const uint32_t id = next_++;
    Packet p;
    if (!Send(type, id, payload) || !Receive(p) || p.id != id || p.type != STATUS) return Result::Broken;
    Reader r(p.body);
    const uint32_t code = r.U32();
    return r.ok ? FromStatus(code) : Result::Broken;
}

Result Client::Close(const std::string& handle) {
    std::string s;
    PutStr(s, handle);
    return Command(CLOSE, s);
}

Result Client::OpenWrite(const std::string& path, bool create, uint32_t mode, std::string& handle) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::string s;
    PutStr(s, path);
    Put32(s, create ? 0x2 | 0x8 | 0x20 : 0x2 | 0x10);  // WRITE|CREAT|EXCL 또는 WRITE|TRUNC
    Put32(s, mode ? 4 : 0);
    if (mode) Put32(s, mode);
    Packet p;
    const Result res = Call(OPEN, s, HANDLE, p);
    if (res != Result::Ok) return res;
    Reader r(p.body);
    handle = r.Str();
    return r.ok ? Result::Ok : Result::Broken;
}

Result Client::Write(const std::string& handle, uint64_t offset, const uint8_t* data, size_t size) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::set<uint32_t> waiting;
    size_t sent = 0;
    Result res = Result::Ok;
    while (!waiting.empty() || (res == Result::Ok && sent < size)) {
        while (res == Result::Ok && sent < size && waiting.size() < kWindow) {
            const size_t len = std::min<size_t>(kChunk, size - sent);
            std::string s;
            PutStr(s, handle);
            Put64(s, offset + sent);
            PutStr(s, std::string(reinterpret_cast<const char*>(data) + sent, len));
            const uint32_t id = next_++;
            if (!Send(WRITE, id, s)) return Result::Broken;
            waiting.insert(id);
            sent += len;
        }
        Packet p;
        if (!Receive(p) || p.type != STATUS || !waiting.erase(p.id)) return Result::Broken;
        Reader r(p.body);
        const uint32_t code = r.U32();
        if (!r.ok) return Result::Broken;
        if (code && res == Result::Ok) res = FromStatus(code);
    }
    return res;
}

Result Client::SetMode(const std::string& handle, uint32_t mode) {
    std::string s;
    PutStr(s, handle);
    Put32(s, 4);
    Put32(s, mode);
    return Command(FSETSTAT, s);
}

Result Client::Replace(const std::string& from, const std::string& to) {
    std::string s;
    if (posixRename_) {
        PutStr(s, "posix-rename@openssh.com");
        PutStr(s, from);
        PutStr(s, to);
        return Command(EXTENDED, s);
    }
    // 확장이 없는 서버는 덮어쓰기를 거절하므로, 원본을 잠시 옮겨 두고 실패하면 되돌린다.
    auto move = [this](const std::string& a, const std::string& b) {
        std::string m;
        PutStr(m, a);
        PutStr(m, b);
        return Command(RENAME, m);
    };
    Result r = move(from, to);
    if (r == Result::Ok || r == Result::Broken) return r;
    const std::string backup = from + ".old";
    if ((r = move(to, backup)) != Result::Ok) return r;
    r = move(from, to);
    if (r == Result::Ok) Remove(backup);
    else if (r != Result::Broken) move(backup, to);
    return r;
}

Result Client::Remove(const std::string& path) {
    std::string s;
    PutStr(s, path);
    return Command(REMOVE, s);
}

namespace {
UploadResult ToUpload(Result r) {
    switch (r) {
    case Result::Ok: return UploadResult::Ok;
    case Result::Denied: return UploadResult::Denied;
    case Result::Broken: return UploadResult::Broken;
    default: return UploadResult::Failed;
    }
}

Version VersionOf(const Entry& e) {
    Version v;
    v.exists = true;
    v.size = e.size;
    v.mtime = e.mtime;
    return v;
}

UploadResult WriteAll(Client& c, const std::string& handle, const UploadSource& source) {
    std::vector<uint8_t> buf(static_cast<size_t>(std::min<uint64_t>(source.size, 1024 * 1024)));
    for (uint64_t off = 0; off < source.size;) {
        const auto n = static_cast<size_t>(std::min<uint64_t>(buf.size(), source.size - off));
        if (!source.read(off, buf.data(), n)) return UploadResult::Changed;
        const Result r = c.Write(handle, off, buf.data(), n);
        if (r != Result::Ok) return ToUpload(r);
        off += n;
    }
    return UploadResult::Ok;
}
}  // namespace

Result GetVersion(Client& c, const std::string& path, Version& out) {
    Entry e;
    const Result r = c.Stat(path, e);
    out = {};
    if (r == Result::NotFound) return Result::Ok;
    if (r == Result::Ok) out = VersionOf(e);
    return r;
}

UploadResult Upload(Client& c, const std::string& path, const Version& expected, bool force,
                    const UploadSource& source, Version& after) {
    after = {};
    Entry current;
    Result r = c.Stat(path, current);
    if (r != Result::Ok && r != Result::NotFound) return ToUpload(r);
    const Version before = r == Result::Ok ? VersionOf(current) : Version{};
    if (!force && !(before == expected)) return UploadResult::Conflict;
    if (before.exists && current.dir) return UploadResult::Failed;
    // 바꿔치기는 폴더 권한만 있으면 되므로, 쓰기 금지된 파일은 여기서 막는다.
    if (before.exists && current.mode && !(current.mode & 0222)) return UploadResult::Denied;

    // 심볼릭 링크면 링크가 아니라 가리키는 파일을 바꾼다.
    std::string target = path;
    if (before.exists && (r = c.RealPath(path, target)) != Result::Ok) return ToUpload(r);

    unsigned long long hash = 14695981039346656037ull;
    for (const char ch : target) hash = (hash ^ static_cast<unsigned char>(ch)) * 1099511628211ull;
    const std::string temp = target.substr(0, target.rfind('/') + 1) + kTempPrefix + std::to_string(hash) + ".tmp";

    // 지난번에 끊긴 업로드의 임시 파일이 남아 있으면 지우고 다시 만든다.
    std::string handle;
    const uint32_t mode = before.exists ? 0600 : 0;
    r = c.OpenWrite(temp, true, mode, handle);
    if (r == Result::Failed) {
        r = c.Remove(temp);
        if (r == Result::Ok) r = c.OpenWrite(temp, true, mode, handle);
    }
    if (r == Result::Broken) return UploadResult::Broken;
    bool direct = false;
    if (r != Result::Ok) {
        if (!before.exists) return ToUpload(r);
        direct = true;
    } else if (before.exists) {
        Entry mine;
        r = c.Stat(temp, mine);
        if (r == Result::Broken) return UploadResult::Broken;
        // 바꿔치기하면 소유자나 그룹이 달라지는 파일은 원본에 직접 쓴다.
        direct = r != Result::Ok || mine.uid != current.uid || mine.gid != current.gid ||
                 c.SetMode(handle, current.mode) != Result::Ok;
        if (direct) {
            c.Close(handle);
            if (c.Remove(temp) == Result::Broken) return UploadResult::Broken;
        }
    }

    if (direct) {
        if (!source.unchanged()) return UploadResult::Changed;
        r = c.OpenWrite(target, false, 0, handle);
        if (r != Result::Ok) return ToUpload(r);
        UploadResult u = WriteAll(c, handle, source);
        if (u == UploadResult::Broken) return u;
        const Result closed = c.Close(handle);
        if (u == UploadResult::Ok) u = ToUpload(closed);
        if (GetVersion(c, path, after) != Result::Ok) return UploadResult::Broken;
        if (u == UploadResult::Ok && after.size != source.size) u = UploadResult::Failed;
        return u == UploadResult::Ok && !source.unchanged() ? UploadResult::Changed : u;
    }

    auto discard = [&](UploadResult u) {
        if (u != UploadResult::Broken) c.Remove(temp);
        return u;
    };
    UploadResult u = WriteAll(c, handle, source);
    if (u == UploadResult::Broken) return u;
    r = c.Close(handle);
    if (u == UploadResult::Ok) u = ToUpload(r);
    if (u != UploadResult::Ok) return discard(u);
    Entry written;
    r = c.Stat(temp, written);
    if (r != Result::Ok || written.size != source.size) return discard(r == Result::Broken ? UploadResult::Broken : UploadResult::Failed);
    if (!source.unchanged()) return discard(UploadResult::Changed);
    // 올리는 동안 서버 쪽이 바뀌지 않았는지 바꿔치기 직전에 다시 본다.
    Version latest;
    r = GetVersion(c, path, latest);
    if (r != Result::Ok) return discard(ToUpload(r));
    if (!(latest == before)) return discard(UploadResult::Conflict);
    r = c.Replace(temp, target);
    if (r != Result::Ok) return discard(ToUpload(r));
    return GetVersion(c, path, after) == Result::Ok ? UploadResult::Ok : UploadResult::Broken;
}

bool SameContent(Client& c, const std::string& path, const UploadSource& source) {
    Entry e;
    std::string handle;
    if (c.Stat(path, e) != Result::Ok || e.dir || e.size != source.size || c.Open(path, handle) != Result::Ok) return false;
    std::vector<uint8_t> a(static_cast<size_t>(std::min<uint64_t>(source.size, 1024 * 1024))), b(a.size());
    bool same = true;
    for (uint64_t off = 0; same && off < source.size;) {
        const auto n = static_cast<size_t>(std::min<uint64_t>(a.size(), source.size - off));
        size_t got = 0;
        same = source.read(off, a.data(), n) && c.Read(handle, off, b.data(), n, got) == Result::Ok && got == n &&
               std::equal(a.begin(), a.begin() + static_cast<std::ptrdiff_t>(n), b.begin());
        off += n;
    }
    c.Close(handle);
    return same;
}

bool SafeName(const std::string& name) {
    if (name.empty() || name.size() > 255 || name == "." || name == "..") return false;
    for (const char c : name)
        if (static_cast<unsigned char>(c) < 32 || std::strchr("<>:\"/\\|?*", c)) return false;
    if (name.back() == '.' || name.back() == ' ') return false;
    // CON, NUL, COM1 같은 Windows 예약 이름은 확장자가 붙어도 쓸 수 없다.
    std::string stem = name.substr(0, name.find('.'));
    while (!stem.empty() && stem.back() == ' ') stem.pop_back();
    for (char& c : stem)
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
    if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL" || stem == "CONIN$" || stem == "CONOUT$")
        return false;
    return !(stem.size() == 4 && (stem.compare(0, 3, "COM") == 0 || stem.compare(0, 3, "LPT") == 0) &&
             stem[3] >= '0' && stem[3] <= '9');
}

// ssh 의 옵션으로 해석되거나 명령에 끼어들 수 있는 글자를 허용하지 않는다.
bool ValidHost(const std::string& host) {
    if (host.empty() || host.size() > 255 || host[0] == '-' || host.back() == '@' || host[0] == '@') return false;
    int at = 0;
    for (size_t i = 0; i < host.size(); ++i) {
        const char c = host[i];
        if (c == '@') {
            if (++at > 1 || host[i + 1] == '-') return false;
        } else if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
                     c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

bool ParseAddress(const std::string& url, Address& out) {
    const std::string scheme = "sftp://";
    if (url.compare(0, scheme.size(), scheme) != 0) return false;
    const size_t slash = url.find('/', scheme.size());
    std::string host = url.substr(scheme.size(), slash == std::string::npos ? slash : slash - scheme.size());
    out = {};
    if (slash != std::string::npos) out.path = url.substr(slash);
    if (out.path == "/~") out.path.clear();
    for (const char c : out.path)
        if (static_cast<unsigned char>(c) < 32) return false;
    const size_t colon = host.find(':');
    if (colon != std::string::npos) {
        const std::string digits = host.substr(colon + 1);
        if (digits.empty() || digits.size() > 5 || digits.find_first_not_of("0123456789") != std::string::npos) return false;
        out.port = std::stoi(digits);
        if (out.port < 1 || out.port > 65535) return false;
        host.resize(colon);
    }
    out.host = host;
    return ValidHost(host);
}

std::string FormatAddress(const Address& a) {
    return "sftp://" + a.host + (a.port ? ":" + std::to_string(a.port) : "") + (a.path.empty() ? "/~" : a.path);
}

}  // namespace sftp
