#pragma once
// SFTP 버전 3 클라이언트. 운영체제와 무관하며, 실제 통로(ssh 프로세스)는 Pipe 로 받는다.
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace sftp {

struct Pipe {
    virtual ~Pipe() = default;
    virtual bool Write(const void* data, size_t size) = 0;  // 전부 쓰면 true
    virtual bool Read(void* data, size_t size) = 0;         // 정확히 size 만큼 읽으면 true
};

struct Entry {
    std::string name;  // UTF-8
    bool dir = false;
    bool link = false;
    uint64_t size = 0;
    uint32_t mtime = 0;
    uint32_t mode = 0;  // 권한 비트
    uint32_t uid = 0, gid = 0;
};

enum class Result { Ok, NotFound, Denied, Failed, Broken };  // Broken: 연결이 끊겨 다시 연결해야 함

// 각 함수는 요청과 응답을 한 번에 끝내며, 여러 스레드에서 불러도 된다.
class Client {
public:
    explicit Client(Pipe& pipe) : pipe_(pipe) {}
    Result Start();
    Result RealPath(const std::string& path, std::string& out);
    Result Stat(const std::string& path, Entry& out);  // 심볼릭 링크를 따라간다.
    Result List(const std::string& path, std::vector<Entry>& out);
    Result Open(const std::string& path, std::string& handle);
    // offset 부터 최대 size 바이트를 읽는다. 파일 끝이면 got 이 size 보다 작다.
    Result Read(const std::string& handle, uint64_t offset, uint8_t* data, size_t size, size_t& got);
    Result Close(const std::string& handle);
    // 이미 있으면 실패하는 새 파일(create) 또는 기존 파일을 비우고 쓰기. mode 0 이면 서버 기본 권한
    Result OpenWrite(const std::string& path, bool create, uint32_t mode, std::string& handle);
    Result Write(const std::string& handle, uint64_t offset, const uint8_t* data, size_t size);
    Result SetMode(const std::string& handle, uint32_t mode);
    Result Replace(const std::string& from, const std::string& to);  // to 가 있으면 한 번에 바꿔치기
    Result Remove(const std::string& path);

private:
    struct Packet {
        uint8_t type = 0;
        uint32_t id = 0;
        std::vector<uint8_t> body;
    };
    bool Send(uint8_t type, uint32_t id, const std::string& payload);
    bool Receive(Packet& p, bool hasId = true);
    Result Call(uint8_t type, const std::string& payload, uint8_t expected, Packet& reply);
    Result Command(uint8_t type, const std::string& payload);  // 상태만 돌아오는 명령

    std::recursive_mutex mutex_;
    bool posixRename_ = false;
    Pipe& pipe_;
    uint32_t next_ = 1;
};

// 업로드하기 전에 알고 있던 서버 파일의 모습. 다르면 그사이 누가 바꾼 것이다.
struct Version {
    bool exists = false;
    uint64_t size = 0;
    uint32_t mtime = 0;
    bool operator==(const Version& o) const {
        return exists == o.exists && (!exists || (size == o.size && mtime == o.mtime));
    }
};
Result GetVersion(Client& c, const std::string& path, Version& out);  // 없는 파일도 Ok

enum class UploadResult { Ok, Conflict, Changed, Denied, Failed, Broken };  // Changed: 올리는 중 원본이 바뀜

struct UploadSource {
    uint64_t size = 0;
    std::function<bool(uint64_t offset, uint8_t* data, size_t size)> read;
    std::function<bool()> unchanged;
};
constexpr const char* kTempPrefix = ".deskzones-";
// 임시 파일로 모두 올려 크기를 확인한 뒤 바꿔치기한다. 도중에 실패해도 서버의 원본은 그대로 남는다.
// 소유자가 달라지거나 폴더에 쓸 수 없을 때만 원본에 직접 쓴다.
// after.exists 가 true 면 결과와 상관없이 서버 파일이 바뀐 것이므로 새 기준으로 삼아야 한다.
UploadResult Upload(Client& c, const std::string& path, const Version& expected, bool force,
                    const UploadSource& source, Version& after);

// 서버 파일의 내용이 source 와 같은지. 올린 직후 연결이 끊겨 결과를 모를 때 충돌로 오해하지 않게 한다.
bool SameContent(Client& c, const std::string& path, const UploadSource& source);

// 서버가 준 이름을 Windows 파일 이름으로 그대로 쓸 수 있는지. 경로 구분자나 .. 를 막는 보안 검사이기도 하다.
bool SafeName(const std::string& name);

// sftp://사용자@서버:포트/경로
struct Address {
    std::string host;  // "사용자@서버" 또는 ~/.ssh/config 의 별칭
    int port = 0;      // 0 이면 지정하지 않음
    std::string path;  // 비어 있으면 홈 폴더
};
bool ParseAddress(const std::string& url, Address& out);
std::string FormatAddress(const Address& a);
bool ValidHost(const std::string& host);

}  // namespace sftp
