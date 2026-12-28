// Mac/Linux 에서 실제 OpenSSH sftp-server 를 상대로 시험한다: tests/run.sh
#include "../src/journal.h"
#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <fstream>
#include <iterator>
#include <algorithm>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)
using namespace sftp;

struct FdPipe : Pipe {
    int in = -1, out = -1;
    bool Write(const void* d, size_t n) override {
        for (auto* p = static_cast<const char*>(d); n;) {
            const ssize_t k = write(out, p, n);
            if (k <= 0) return false;
            p += k; n -= size_t(k);
        }
        return true;
    }
    bool Read(void* d, size_t n) override {
        for (auto* p = static_cast<char*>(d); n;) {
            const ssize_t k = read(in, p, n);
            if (k <= 0) return false;
            p += k; n -= size_t(k);
        }
        return true;
    }
};

// 미리 정한 바이트만 돌려주는 가짜 서버: 비정상 응답 시험용
struct Canned : Pipe {
    std::string data; size_t at = 0;
    bool Write(const void*, size_t) override { return true; }
    bool Read(void* d, size_t n) override {
        if (data.size() - at < n) return false;
        data.copy(static_cast<char*>(d), n, at); at += n; return true;
    }
};
static std::string U32(uint32_t v) { return {char(v >> 24), char(v >> 16), char(v >> 8), char(v)}; }

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    int a[2], b[2];
    if (pipe(a) || pipe(b)) return 2;
    const pid_t pid = fork();
    if (!pid) {
        dup2(a[0], 0); dup2(b[1], 1);
        for (int fd : {a[0], a[1], b[0], b[1]}) close(fd);
        execl(argv[1], argv[1], static_cast<char*>(nullptr));
        _exit(127);
    }
    close(a[0]); close(b[1]);
    FdPipe p; p.in = b[0]; p.out = a[1];
    Client c(p);
    const std::string root = argv[2];
    CHECK(c.Start() == Result::Ok);
    std::string real;
    CHECK(c.RealPath(".", real) == Result::Ok && real[0] == '/');

    std::vector<Entry> list;
    CHECK(c.List(root, list) == Result::Ok);
    auto find = [&](const std::string& n) -> const Entry* { for (auto& e : list) if (e.name == n) return &e; return nullptr; };
    CHECK(find("big.bin") && find("big.bin")->size == 7000001 && !find("big.bin")->dir && find("big.bin")->mtime > 1600000000);
    CHECK(find("empty") && find("empty")->size == 0);
    CHECK(find("sub") && find("sub")->dir);
    CHECK(find("dirlink") && find("dirlink")->dir && !find("dirlink")->link);
    CHECK(find("filelink") && find("filelink")->size == 7000001);
    CHECK(find("broken") && find("broken")->link);
    CHECK(find("한글 이름.txt") != nullptr);
    CHECK(c.List(root + "/many", list) == Result::Ok && list.size() == 1500);
    CHECK(c.List(root + "/none", list) == Result::NotFound);
    CHECK(c.List(root + "/locked", list) == Result::Denied);

    std::ifstream f(root + "/big.bin", std::ios::binary);
    const std::string want((std::istreambuf_iterator<char>(f)), {});
    std::string h, all;
    CHECK(c.Open(root + "/big.bin", h) == Result::Ok);
    std::vector<uint8_t> buf(1 << 20);
    for (uint64_t off = 0;;) {
        size_t got = 0;
        if (c.Read(h, off, buf.data(), buf.size(), got) != Result::Ok) { CHECK(false); break; }
        all.append(reinterpret_cast<char*>(buf.data()), got); off += got;
        if (got < buf.size()) break;
    }
    CHECK(all == want);
    size_t got = 0;
    CHECK(c.Read(h, 4096, buf.data(), 100000, got) == Result::Ok && got == 100000 && want.compare(4096, 100000, reinterpret_cast<char*>(buf.data()), 100000) == 0);
    CHECK(c.Read(h, 9000000, buf.data(), 10, got) == Result::Ok && got == 0);
    CHECK(c.Close(h) == Result::Ok);
    CHECK(c.Open(root + "/none", h) == Result::NotFound);
    CHECK(c.Open(root + "/empty", h) == Result::Ok && c.Read(h, 0, buf.data(), 10, got) == Result::Ok && got == 0 && c.Close(h) == Result::Ok);
    // ---------- 업로드 ----------
    auto slurp = [&](const std::string& n) { std::ifstream i(root + "/" + n, std::ios::binary); return std::string((std::istreambuf_iterator<char>(i)), {}); };
    auto put = [&](const std::string& n, const std::string& d) { std::ofstream(root + "/" + n, std::ios::binary) << d; };
    auto source = [](const std::string& d) {
        UploadSource u; u.size = d.size();
        u.read = [&d](uint64_t o, uint8_t* p2, size_t n) { d.copy(reinterpret_cast<char*>(p2), n, size_t(o)); return true; };
        u.unchanged = [] { return true; };
        return u;
    };
    auto temps = [&] { std::vector<Entry> l; c.List(root, l); int n = 0; for (auto& e : l) n += e.name.compare(0, 11, kTempPrefix) == 0; return n; };
    auto version = [&](const std::string& n) { Version v; CHECK(GetVersion(c, root + "/" + n, v) == Result::Ok); return v; };
    const std::string big = want + "tail", small = "hello";
    Version after;
    // 새 파일, 빈 파일, 큰 파일로 교체(권한 유지)
    CHECK(Upload(c, root + "/new.txt", {}, false, source(small), after) == UploadResult::Ok && slurp("new.txt") == small && after.size == 5);
    const std::string none;
    CHECK(Upload(c, root + "/zero", {}, false, source(none), after) == UploadResult::Ok && after.exists && after.size == 0);
    chmod((root + "/new.txt").c_str(), 0750);
    CHECK(Upload(c, root + "/new.txt", version("new.txt"), false, source(big), after) == UploadResult::Ok && slurp("new.txt") == big);
    struct stat st{};
    CHECK(stat((root + "/new.txt").c_str(), &st) == 0 && (st.st_mode & 07777) == 0750 && after == version("new.txt"));
    // 충돌: 내용이 바뀜, 새 파일인데 이미 있음, 서버에서 지워짐. force 면 덮어씀
    put("c.txt", "one"); const Version old = version("c.txt"); put("c.txt", "changed by other");
    CHECK(Upload(c, root + "/c.txt", old, false, source(small), after) == UploadResult::Conflict && slurp("c.txt") == "changed by other" && !after.exists);
    CHECK(Upload(c, root + "/c.txt", {}, false, source(small), after) == UploadResult::Conflict);
    CHECK(Upload(c, root + "/gone.txt", old, false, source(small), after) == UploadResult::Conflict && access((root + "/gone.txt").c_str(), F_OK) != 0);
    CHECK(Upload(c, root + "/c.txt", old, true, source(small), after) == UploadResult::Ok && slurp("c.txt") == small);
    // 올리는 도중 서버 파일이 바뀌면 마지막 확인에서 멈춘다.
    { UploadSource u = source(small); u.unchanged = [&] { put("c.txt", "raced!"); return true; };
      CHECK(Upload(c, root + "/c.txt", version("c.txt"), false, u, after) == UploadResult::Conflict && slurp("c.txt") == "raced!"); }
    // 올리는 도중 내 파일이 바뀌거나 읽지 못하면 서버는 그대로
    { UploadSource u = source(small); u.unchanged = [] { return false; };
      CHECK(Upload(c, root + "/c.txt", version("c.txt"), false, u, after) == UploadResult::Changed && slurp("c.txt") == "raced!"); }
    { UploadSource u = source(big); u.read = [](uint64_t o, uint8_t* p2, size_t n) { std::fill(p2, p2 + n, uint8_t(1)); return o == 0; };
      CHECK(Upload(c, root + "/c.txt", version("c.txt"), false, u, after) == UploadResult::Changed && slurp("c.txt") == "raced!"); }
    // 링크는 유지하고 대상만 바꾼다.
    symlink("c.txt", (root + "/clink").c_str());
    CHECK(Upload(c, root + "/clink", version("clink"), false, source(small), after) == UploadResult::Ok && slurp("c.txt") == small);
    CHECK(lstat((root + "/clink").c_str(), &st) == 0 && S_ISLNK(st.st_mode));
    // 폴더에는 쓸 수 없지만 파일에는 쓸 수 있는 경우 직접 쓴다. 새 파일은 거부된다.
    put("sub/f.txt", "before"); chmod((root + "/sub").c_str(), 0555);
    CHECK(Upload(c, root + "/sub/f.txt", version("sub/f.txt"), false, source(small), after) == UploadResult::Ok && slurp("sub/f.txt") == small && after.size == 5);
    CHECK(Upload(c, root + "/sub/g.txt", {}, false, source(small), after) == UploadResult::Denied);
    chmod((root + "/sub").c_str(), 0755);
    chmod((root + "/c.txt").c_str(), 0444);
    CHECK(Upload(c, root + "/c.txt", version("c.txt"), true, source(big), after) == UploadResult::Denied && slurp("c.txt") == small);
    CHECK(Upload(c, root + "/sub", version("sub"), true, source(small), after) == UploadResult::Failed);
    chmod((root + "/c.txt").c_str(), 0644);
    CHECK(SameContent(c, root + "/c.txt", source(small)) && !SameContent(c, root + "/c.txt", source(big)));
    { const std::string other = "hellO"; CHECK(!SameContent(c, root + "/c.txt", source(other)) && !SameContent(c, root + "/nope", source(small))); }
    // 수정본 판단과 기록
    FileRecord rec; rec.size = 5; rec.written = 100; rec.marked = true; rec.server = {true, 5, 9};
    CHECK(!IsDirty(&rec, true, 5, 100) && IsDirty(&rec, true, 6, 100) && IsDirty(&rec, true, 5, 101) && IsDirty(&rec, false, 5, 100));
    CHECK(IsDirty(nullptr, false, 5, 1) && !IsDirty(nullptr, true, 5, 1) && rec.Expected() == rec.server);
    rec.content = {true, 4, 8}; CHECK(rec.Expected() == rec.content);
    Journal j; j["sub/한글 이름 .txt"] = rec; j["a"] = FileRecord{};
    const std::string text = WriteJournal(j);
    const Journal back = ReadJournal(text);
    CHECK(back.size() == 2 && WriteJournal(back) == text && back.at("sub/한글 이름 .txt").written == 100);
    CHECK(ReadJournal("").empty() && ReadJournal("x\n1 2").empty() && ReadJournal("DeskZones 1\n1 2 3\n1 1 1 1 1 1 1 1 1 \n1 5 9 0 0 0 5 7 1 ok\n1 5 9 0 0 0 5 7 1 cut").size() == 1);
    CHECK(IsScratchName("~$보고서.docx") && IsScratchName("~WRL0001.tmp") && IsScratchName("A.TMP") && IsScratchName(".a.swp") && !IsScratchName("보고서.docx") && !IsScratchName(".bashrc") && !IsScratchName("tmp"));
    CHECK(temps() == 0);
    // 지난 업로드의 찌꺼기가 있어도 성공한다: 도중에 서버를 죽여 임시 파일을 남긴다.
    { UploadSource u = source(big); u.read = [&](uint64_t o, uint8_t* p2, size_t n) { big.copy(reinterpret_cast<char*>(p2), n, size_t(o)); if (o) { kill(pid, SIGKILL); waitpid(pid, nullptr, 0); } return true; };
      signal(SIGPIPE, SIG_IGN);
      CHECK(Upload(c, root + "/c.txt", version("c.txt"), false, u, after) == UploadResult::Broken && slurp("c.txt") == small); }
    {
        int a2[2], b2[2]; if (pipe(a2) || pipe(b2)) return 2;
        const pid_t pid2 = fork();
        if (!pid2) { dup2(a2[0], 0); dup2(b2[1], 1); for (int fd : {a2[0], a2[1], b2[0], b2[1]}) close(fd); execl(argv[1], argv[1], static_cast<char*>(nullptr)); _exit(127); }
        close(a2[0]); close(b2[1]);
        FdPipe p2; p2.in = b2[0]; p2.out = a2[1];
        Client d(p2); CHECK(d.Start() == Result::Ok);
        std::vector<Entry> l; d.List(root, l); int left = 0; for (auto& e : l) left += e.name.compare(0, 11, kTempPrefix) == 0;
        CHECK(left == 1);
        Version v; CHECK(GetVersion(d, root + "/c.txt", v) == Result::Ok);
        CHECK(Upload(d, root + "/c.txt", v, false, source(big), after) == UploadResult::Ok && slurp("c.txt") == big);
        d.List(root, l); left = 0; for (auto& e : l) left += e.name.compare(0, 11, kTempPrefix) == 0;
        CHECK(left == 0);
        kill(pid2, SIGKILL); waitpid(pid2, nullptr, 0);
    }
    kill(pid, SIGKILL); waitpid(pid, nullptr, 0); signal(SIGPIPE, SIG_IGN);
    CHECK(c.List(root, list) == Result::Broken);

    // 비정상 응답: 너무 큰 길이, 개수만 크고 내용이 없는 목록, 잘린 응답
    { Canned x; x.data = U32(0x7fffffff); Client k(x); CHECK(k.Start() == Result::Broken); }
    { Canned x; x.data = U32(9) + char(104) + U32(1) + U32(0xffffffff); Client k(x); std::string o; CHECK(k.RealPath(".", o) == Result::Broken); }
    { Canned x; x.data = U32(13) + char(102) + U32(1) + U32(4) + "hndl" + U32(9) + char(104) + U32(2) + U32(0xffffffff); Client k(x); CHECK(k.List("/", list) == Result::Broken); }
    { Canned x; x.data = U32(9) + char(103) + U32(1) + U32(500); Client k(x); CHECK(k.Read("h", 0, buf.data(), 10, got) == Result::Broken); }

    for (const char* bad : {"", ".", "..", "a/b", "a\\b", "..\\x", "a:b", "CON", "nul.txt", "com1.log", "end.", "end ", "a\nb", "q?"}) CHECK(!SafeName(bad));
    for (const char* ok : {"a", ".bashrc", "한글.txt", "console", "com10", "a b.c"}) CHECK(SafeName(ok));
    for (const char* bad : {"", "-oProxyCommand=x", "u@-x", "a b", "a;b", "@h", "u@", "a@b@c", "h\"x"}) CHECK(!ValidHost(bad));
    for (const char* ok : {"me@example.com", "myserver", "u_1@10.0.0.2"}) CHECK(ValidHost(ok));
    Address ad;
    CHECK(ParseAddress("sftp://me@h:2222/var/a b", ad) && ad.host == "me@h" && ad.port == 2222 && ad.path == "/var/a b" && FormatAddress(ad) == "sftp://me@h:2222/var/a b");
    CHECK(ParseAddress("sftp://h/~", ad) && ad.path.empty() && ad.port == 0 && FormatAddress(ad) == "sftp://h/~");
    CHECK(ParseAddress("sftp://h/", ad) && ad.path == "/");
    CHECK(!ParseAddress("sftp://h:0/", ad) && !ParseAddress("sftp://h:99999/", ad) && !ParseAddress("sftp://-x/", ad) && !ParseAddress("C:\\a", ad));
    std::printf(failures ? "%d failed\n" : "all passed\n", failures);
    return failures != 0;
}
