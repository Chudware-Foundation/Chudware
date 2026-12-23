#include "security/integrity.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <numeric>
#include <tuple>
#include <mutex>
#include <set>
#include <thread>
#include <sstream>
#include <utility>

#include <nlohmann/json.hpp>
#include "security/release_keys.h"
#include "security/sha256_lanes.h"
extern "C" {
#include "util/tweetnacl.h"
}
#if defined(_WIN32)
#include <windows.h>
#include <bcrypt.h>  // CNG SHA-256 for payload files; bcrypt is already linked for randombytes
#include <appmodel.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

// SHA-256 is the whole cost of payload verification (~835 MB on a packaged install,
// 437 MB of it a single libcef.so that no amount of cross-file threading can split).
// x86-64 SHA-NI does the same compression an order of magnitude faster, so use it
// when the CPU reports it and keep the portable scalar path as the fallback. MSVC
// cannot build that target-attribute path, so Windows hashes payload files through
// CNG instead (PayloadSha256 below), which uses SHA-NI itself where the CPU has it.
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#define CHUDWARE_SHA256_NI 1
#include <immintrin.h>
#endif

namespace chudware::security {
namespace fs = std::filesystem;
using json = nlohmann::json;
namespace {
constexpr std::string_view kSchema = "chudware-payload-v1";
IntegrityResult fail(IntegrityReason r, std::string d, fs::path root = {}) { return {false,r,std::move(root),std::move(d),{}}; }
bool readFile(const fs::path& p,std::string& out,std::size_t cap){std::ifstream f(p,std::ios::binary);if(!f)return false;f.seekg(0,std::ios::end);auto n=f.tellg();if(n<0||static_cast<std::uintmax_t>(n)>cap)return false;out.resize(static_cast<std::size_t>(n));f.seekg(0);return out.empty()||static_cast<bool>(f.read(out.data(),n));}
int b64(unsigned char c){if(c>='A'&&c<='Z')return c-'A';if(c>='a'&&c<='z')return c-'a'+26;if(c>='0'&&c<='9')return c-'0'+52;if(c=='+')return 62;if(c=='/')return 63;return-1;}
bool decode64(std::string_view in,std::vector<unsigned char>& out){while(!in.empty()&&(in.back()=='\n'||in.back()=='\r'))in.remove_suffix(1);if(in.empty()||in.size()%4)return false;out.clear();unsigned acc=0;int bits=0;for(std::size_t i=0;i<in.size();++i){unsigned char c=in[i];if(c=='='){if(i+2<in.size())return false;continue;}int v=b64(c);if(v<0)return false;acc=(acc<<6)|static_cast<unsigned>(v);bits+=6;if(bits>=8){bits-=8;out.push_back(static_cast<unsigned char>((acc>>bits)&255));}}return out.size()==64;}
bool exact(const json&o,std::initializer_list<const char*> ks){if(!o.is_object()||o.size()!=ks.size())return false;for(auto k:ks)if(!o.contains(k))return false;return true;}
// Whether `s` is plainly safe: printable ASCII, no ':' or backslash, and every '/'-separated
// component non-empty and neither "." nor "..". Anything else is left to the fs::path rules in
// safePath; building one path object per manifest row took ~0.2 s for 36k rows on Windows.
bool plainSafePath(std::string_view s) {
    if (s.empty() || s.size() > 4096) return false;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= s.size(); ++i) {
        if (i == s.size() || s[i] == '/') {
            const std::string_view part = s.substr(start, i - start);
            if (part.empty() || part == "." || part == "..") return false;
            start = i + 1;
        } else if (s[i] < 0x20 || s[i] > 0x7e || s[i] == ':' || s[i] == '\\') {
            return false;
        }
    }
    return true;
}
bool safePath(std::string_view s){if(plainSafePath(s))return true;if(s.empty()||s.size()>4096||s.front()=='/'||s.front()=='\\'||s.find('\\')!=s.npos||s.find('\0')!=s.npos)return false;fs::path p{std::string(s)};if(p.is_absolute()||p.has_root_name())return false;for(const auto&c:p)if(c=="."||c==".."||c.empty())return false;return p.generic_string()==s;}

#ifdef CHUDWARE_SHA256_NI
// Intel SHA extensions: compress `blocks` 64-byte blocks into the standard
// {a,b,c,d,e,f,g,h} state. Same layout and same result as the scalar block()
// below — pinned by kShaNiMatchesScalar in the self-test at the bottom of this
// file, which also compares against published vectors.
__attribute__((target("sha,sse4.1,ssse3")))
void sha256NiBlocks(std::uint32_t* h, const unsigned char* p, std::size_t blocks) {
    const __m128i mask = _mm_set_epi64x(0x0c0d0e0f08090a0bLL, 0x0405060700010203LL);
    __m128i tmp = _mm_loadu_si128(reinterpret_cast<const __m128i*>(h));
    __m128i state1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(h + 4));
    tmp = _mm_shuffle_epi32(tmp, 0xB1);
    state1 = _mm_shuffle_epi32(state1, 0x1B);
    __m128i state0 = _mm_alignr_epi8(tmp, state1, 8);
    state1 = _mm_blend_epi16(state1, tmp, 0xF0);

    while (blocks--) {
        const __m128i abef = state0;
        const __m128i cdgh = state1;
        __m128i m0 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)), mask);
        __m128i m1 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16)), mask);
        __m128i m2 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 32)), mask);
        __m128i m3 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 48)), mask);
        __m128i msg;

        // Rounds 0-3 / 4-7 / 8-11: schedule words are still raw message words.
        msg = _mm_add_epi32(m0, _mm_set_epi64x(static_cast<long long>(0xE9B5DBA5B5C0FBCFULL), static_cast<long long>(0x71374491428A2F98ULL)));
        state1 = _mm_sha256rnds2_epu32(state1, state0, msg);
        state0 = _mm_sha256rnds2_epu32(state0, state1, _mm_shuffle_epi32(msg, 0x0E));

        msg = _mm_add_epi32(m1, _mm_set_epi64x(static_cast<long long>(0xAB1C5ED5923F82A4ULL), static_cast<long long>(0x59F111F13956C25BULL)));
        state1 = _mm_sha256rnds2_epu32(state1, state0, msg);
        state0 = _mm_sha256rnds2_epu32(state0, state1, _mm_shuffle_epi32(msg, 0x0E));
        m0 = _mm_sha256msg1_epu32(m0, m1);

        msg = _mm_add_epi32(m2, _mm_set_epi64x(static_cast<long long>(0x550C7DC3243185BEULL), static_cast<long long>(0x12835B01D807AA98ULL)));
        state1 = _mm_sha256rnds2_epu32(state1, state0, msg);
        state0 = _mm_sha256rnds2_epu32(state0, state1, _mm_shuffle_epi32(msg, 0x0E));
        m1 = _mm_sha256msg1_epu32(m1, m2);

        // Rounds 12-15 onward: each group also extends the schedule (msg2) for the
        // group four ahead, exactly like w[i] = w[i-16] + s0 + w[i-7] + s1 scalar-side.
        static const unsigned long long kRound[13][2] = {
            {0x80DEB1FE72BE5D74LL, 0xC19BF1749BDC06A7LL},
            {0xEFBE4786E49B69C1LL, 0x240CA1CC0FC19DC6LL},
            {0x4A7484AA2DE92C6FLL, 0x76F988DA5CB0A9DCLL},
            {0xA831C66D983E5152LL, 0xBF597FC7B00327C8LL},
            {0xD5A79147C6E00BF3LL, 0x1429296706CA6351LL},
            {0x2E1B213827B70A85LL, 0x53380D134D2C6DFCLL},
            {0x766A0ABB650A7354LL, 0x92722C8581C2C92ELL},
            {0xA81A664BA2BFE8A1LL, 0xC76C51A3C24B8B70LL},
            {0xD6990624D192E819LL, 0x106AA070F40E3585LL},
            {0x1E376C0819A4C116LL, 0x34B0BCB52748774CLL},
            {0x4ED8AA4A391C0CB3LL, 0x682E6FF35B9CCA4FLL},
            {0x78A5636F748F82EELL, 0x8CC7020884C87814LL},
            {0xA4506CEB90BEFFFALL, 0xC67178F2BEF9A3F7LL},
        };
        __m128i* const w[4] = {&m0, &m1, &m2, &m3};
        for (int g = 3; g <= 15; ++g) {
            const int j = g & 3;
            __m128i& cur = *w[j];
            __m128i& nxt = *w[(j + 1) & 3];
            __m128i& prv = *w[(j + 3) & 3];
            msg = _mm_add_epi32(cur, _mm_set_epi64x(static_cast<long long>(kRound[g - 3][1]),
                                                   static_cast<long long>(kRound[g - 3][0])));
            state1 = _mm_sha256rnds2_epu32(state1, state0, msg);
            if (g < 15) {
                nxt = _mm_add_epi32(nxt, _mm_alignr_epi8(cur, prv, 4));
                nxt = _mm_sha256msg2_epu32(nxt, cur);
            }
            state0 = _mm_sha256rnds2_epu32(state0, state1, _mm_shuffle_epi32(msg, 0x0E));
            if (g < 13) prv = _mm_sha256msg1_epu32(prv, cur);
        }

        state0 = _mm_add_epi32(state0, abef);
        state1 = _mm_add_epi32(state1, cdgh);
        p += 64;
    }

    tmp = _mm_shuffle_epi32(state0, 0x1B);
    state1 = _mm_shuffle_epi32(state1, 0xB1);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(h), _mm_blend_epi16(tmp, state1, 0xF0));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(h + 4), _mm_alignr_epi8(state1, tmp, 8));
}

bool shaNiUsable() {
    static const bool ok = __builtin_cpu_supports("sha") &&
                           __builtin_cpu_supports("sse4.1") &&
                           __builtin_cpu_supports("ssse3");
    return ok;
}
#endif  // CHUDWARE_SHA256_NI

class Sha256 { public:void add(const unsigned char*p,std::size_t n){total_+=n;append(p,n);}std::array<unsigned char,32> finish(){auto bits=total_*8;unsigned char one=0x80,pad=0;append(&one,1);while(used_!=56)append(&pad,1);unsigned char len[8];for(int i=0;i<8;++i)len[7-i]=static_cast<unsigned char>(bits>>(i*8));append(len,8);std::array<unsigned char,32>o{};for(int i=0;i<8;++i)for(int j=0;j<4;++j)o[i*4+j]=static_cast<unsigned char>(h_[i]>>(24-j*8));return o;}private:static std::uint32_t r(std::uint32_t x,int n){return(x>>n)|(x<<(32-n));}void append(const unsigned char*p,std::size_t n){if(used_){std::size_t take=std::min(n,std::size_t(64)-used_);std::memcpy(buf_.data()+used_,p,take);used_+=take;p+=take;n-=take;if(used_==64){compress(buf_.data(),1);used_=0;}}if(n>=64){const std::size_t whole=n/64;compress(p,whole);p+=whole*64;n-=whole*64;}if(n){std::memcpy(buf_.data()+used_,p,n);used_+=n;}}void compress(const unsigned char*p,std::size_t blocks){
#ifdef CHUDWARE_SHA256_NI
if(shaNiUsable()){sha256NiBlocks(h_,p,blocks);return;}
#endif
for(std::size_t i=0;i<blocks;++i)block(p+i*64);}void block(const unsigned char*p){static const std::uint32_t K[64]={0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};std::uint32_t w[64];for(int i=0;i<16;++i)w[i]=(static_cast<std::uint32_t>(p[i*4])<<24)|(static_cast<std::uint32_t>(p[i*4+1])<<16)|(static_cast<std::uint32_t>(p[i*4+2])<<8)|p[i*4+3];for(int i=16;i<64;++i)w[i]=w[i-16]+(r(w[i-15],7)^r(w[i-15],18)^(w[i-15]>>3))+w[i-7]+(r(w[i-2],17)^r(w[i-2],19)^(w[i-2]>>10));auto a=h_[0],b=h_[1],c=h_[2],d=h_[3],e=h_[4],f=h_[5],g=h_[6],z=h_[7];for(int i=0;i<64;++i){auto t1=z+(r(e,6)^r(e,11)^r(e,25))+((e&f)^(~e&g))+K[i]+w[i];auto t2=(r(a,2)^r(a,13)^r(a,22))+((a&b)^(a&c)^(b&c));z=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2;}h_[0]+=a;h_[1]+=b;h_[2]+=c;h_[3]+=d;h_[4]+=e;h_[5]+=f;h_[6]+=g;h_[7]+=z;}std::uint64_t total_=0;std::size_t used_=0;std::array<unsigned char,64>buf_{};std::uint32_t h_[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};};
std::string hex(const std::array<unsigned char,32>&d){std::ostringstream s;for(auto b:d)s<<std::hex<<std::setw(2)<<std::setfill('0')<<static_cast<int>(b);return s.str();}

#if defined(_WIN32)
// One SHA-256 provider for the process, opened on first use and never closed. A CNG
// algorithm handle may be shared across threads (hashRows fans out); hash objects may
// not, so each PayloadSha256 creates its own. nullptr when CNG is unavailable.
BCRYPT_ALG_HANDLE cngSha256Provider() {
    static const BCRYPT_ALG_HANDLE provider = [] {
        BCRYPT_ALG_HANDLE h = nullptr;
        return BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&h, BCRYPT_SHA256_ALGORITHM, nullptr, 0))
                   ? h : nullptr;
    }();
    return provider;
}

// Payload file digest on Windows: CNG, ~1.7x the scalar Sha256 on a CPU without SHA-NI
// (measured 2026-12) and SHA-NI-accelerated on CPUs that have it. If CNG cannot start a hash (before any byte is fed) this uses the software
// Sha256 every Windows build used before, so the verdict is the same either way. A CNG
// error after bytes were fed cannot be recovered without re-reading the file, so
// finish() then reports failure and the caller fails closed with IoError.
class PayloadSha256 {
public:
    PayloadSha256() {
        if (BCRYPT_ALG_HANDLE p = cngSha256Provider();
            p && !BCRYPT_SUCCESS(BCryptCreateHash(p, &cng_, nullptr, 0, nullptr, 0, 0)))
            cng_ = nullptr;
    }
    ~PayloadSha256() { if (cng_) BCryptDestroyHash(cng_); }
    PayloadSha256(const PayloadSha256&) = delete;
    PayloadSha256& operator=(const PayloadSha256&) = delete;
    bool usesCng() const { return cng_ != nullptr; }
    void add(const unsigned char* p, std::size_t n) {
        if (!cng_) { sw_.add(p, n); return; }
        while (n && ok_) {
            const ULONG take = static_cast<ULONG>(std::min<std::size_t>(n, 1u << 30));
            ok_ = BCRYPT_SUCCESS(BCryptHashData(cng_, const_cast<PUCHAR>(p), take, 0));
            p += take;
            n -= take;
        }
    }
    bool finish(std::array<unsigned char, 32>& out) {
        if (!cng_) { out = sw_.finish(); return true; }
        return ok_ && BCRYPT_SUCCESS(BCryptFinishHash(cng_, out.data(), 32, 0));
    }
private:
    Sha256 sw_;
    BCRYPT_HASH_HANDLE cng_ = nullptr;
    bool ok_ = true;
};
#endif

#if defined(_WIN32)
// hostd pins the payload rows it verifies at startup (verifyPayloadManifestPinned): the
// handle each row was hashed through stays open, sharing read and delete but never write,
// until the process exits. While it is held no process can open the file for writing, and
// NTFS also refuses that deny-write open while a user-writable mapping of the file exists,
// so the file keeps the bytes that were hashed. A later ProtectedOperation check in the
// same process (every worker/agent spawn) accepts a row without re-reading it only when
// the path still names the pinned file -- same volume, same 128-bit file ID, read live from
// both handles -- and the re-authenticated manifest still expects the size and digest that
// were verified. A renamed-away or replaced file, a changed manifest row, or any failed
// query falls through to the full hash, which fails closed exactly as before. Pins live
// in this process's memory only; nothing about them is ever written to disk.
struct PinnedRow {
    HANDLE handle = nullptr;
    std::uintmax_t size = 0;
    std::string sha256;
};
struct PayloadPins {
    std::mutex mutex;
    fs::path root;
    std::map<std::string, PinnedRow> rows;
};
// Never destroyed: a spawn thread may still check pins while statics are torn down.
PayloadPins& payloadPins() { static auto* pins = new PayloadPins; return *pins; }

bool sameFile(HANDLE a, HANDLE b) {
    FILE_ID_INFO x{}, y{};
    return GetFileInformationByHandleEx(a, FileIdInfo, &x, sizeof x) &&
           GetFileInformationByHandleEx(b, FileIdInfo, &y, sizeof y) &&
           x.VolumeSerialNumber == y.VolumeSerialNumber &&
           std::memcmp(x.FileId.Identifier, y.FileId.Identifier, sizeof x.FileId.Identifier) == 0;
}

// Only NTFS gives a file one ID for its whole life (renames included) and never reuses
// it while the file exists; a pinned file is held open, so it always exists. FAT IDs
// follow the directory entry and ReFS IDs can change on a move, so other volumes are
// never pinned and every check there re-hashes.
bool pinnableVolume(HANDLE h) {
    wchar_t name[MAX_PATH + 1] = {};
    return GetVolumeInformationByHandleW(h, nullptr, 0, nullptr, nullptr, nullptr, name, MAX_PATH + 1) &&
           _wcsicmp(name, L"NTFS") == 0;
}

bool unchangedSincePinned(const fs::path& root, std::string_view rel, std::uintmax_t size,
                          std::string_view sha256) {
    const HANDLE now = CreateFileW((root / fs::path(std::string(rel))).c_str(), FILE_READ_ATTRIBUTES,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                   OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (now == INVALID_HANDLE_VALUE) return false;
    bool same = false;
    {
        auto& pins = payloadPins();
        std::lock_guard<std::mutex> lock(pins.mutex);
        const auto it = pins.root == root ? pins.rows.find(std::string(rel)) : pins.rows.end();
        same = it != pins.rows.end() && it->second.size == size && it->second.sha256 == sha256 &&
               sameFile(it->second.handle, now);
    }
    CloseHandle(now);
    return same;
}
#endif

#if defined(_WIN32)
// A Microsoft Store (MSIX) install lives in its package folder under WindowsApps, which
// only the deployment service writes, and the package declares uap10 content enforcement
// (packaging/windows/AppxManifest.xml), so Windows checks every file it loads against the
// package's signed block map. Hashing the ~800 MB payload again at each start held the
// GUI ~6 s before it reached the daemon, and hostd as long again before it listened. For a
// root inside this process's own package the manifest is still authenticated in full; only
// the Startup and ProtectedOperation file hashes are left to Windows. Full mode, a process
// without package identity, and any root outside the package keep hashing.
bool insideOwnPackage(const fs::path& root) {
    UINT32 length = 0;
    if (GetCurrentPackagePath(&length, nullptr) != ERROR_INSUFFICIENT_BUFFER || !length) return false;
    std::wstring package(length, L'\0');
    if (GetCurrentPackagePath(&length, package.data()) != ERROR_SUCCESS) return false;
    package.resize(wcsnlen(package.c_str(), package.size()));
    const std::wstring base = fs::path(package).lexically_normal().wstring();
    const std::wstring path = root.lexically_normal().wstring();
    if (base.empty() || path.size() < base.size() ||
        _wcsnicmp(path.c_str(), base.c_str(), base.size()) != 0)
        return false;
    return path.size() == base.size() || base.back() == L'\\' || path[base.size()] == L'\\';
}
#endif

// One manifest-owned file, opened and checked for everything but its bytes. open() reports a
// refusal in `verdict` and returns false; conclude() compares size and digest and closes.
class EntryFile {
public:
    EntryFile() = default;
    ~EntryFile() { close(); }
    EntryFile(const EntryFile&) = delete;
    EntryFile& operator=(const EntryFile&) = delete;

    FileVerdict verdict;

    bool open(const fs::path& root, std::string_view rel, std::string_view expectedHash,
              std::uint32_t expectedMode, bool sharePinned) {
        verdict = {false, IntegrityReason::IoError, std::string(rel), {}};
        if (!safePath(rel) || expectedHash.size() != 64 ||
            !std::all_of(expectedHash.begin(), expectedHash.end(), [](unsigned char c) {
                return std::isdigit(c) || (c >= 'a' && c <= 'f');
            }))
            return refuse(IntegrityReason::UnsafePath, "unsafe path or hash");
        const auto path = root / fs::path(std::string(rel));
#if defined(_WIN32)
        (void)expectedMode;
        // A pinned open shares delete as well as read, so renames around a running hostd
        // keep working; it never shares write.
        handle_ = CreateFileW(path.c_str(), GENERIC_READ,
                              sharePinned ? FILE_SHARE_READ | FILE_SHARE_DELETE : FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) {
            handle_ = nullptr;
            return refuse(IntegrityReason::MissingFile, "open failed");
        }
        BY_HANDLE_FILE_INFORMATION st{};
        if (!GetFileInformationByHandle(handle_, &st) ||
            (st.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)))
            return refuse(IntegrityReason::SymlinkRejected, "not regular non-reparse file");
        size_ = (static_cast<std::uintmax_t>(st.nFileSizeHigh) << 32) | st.nFileSizeLow;
#else
        (void)sharePinned;
        fd_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd_ < 0)
            return refuse(errno == ELOOP ? IntegrityReason::SymlinkRejected
                                         : IntegrityReason::MissingFile, std::strerror(errno));
        struct stat st{};
        if (::fstat(fd_, &st) || !S_ISREG(st.st_mode))
            return refuse(IntegrityReason::NotRegularFile, "not regular");
        size_ = st.st_size;
        if (expectedMode && (static_cast<std::uint32_t>(st.st_mode) & 0777) != expectedMode)
            return refuse(IntegrityReason::ModeMismatch, "mode mismatch");
#endif
        return true;
    }

    // The next bytes, 0 at the end of the file, or -1 after a read error (reported in `verdict`).
    std::ptrdiff_t read(unsigned char* buffer, std::size_t capacity) {
#if defined(_WIN32)
        DWORD n = 0;
        if (ReadFile(handle_, buffer, static_cast<DWORD>(capacity), &n, nullptr)) return n;
        refuse(IntegrityReason::IoError, "read failed");
        return -1;
#else
        for (;;) {
            const ssize_t n = ::read(fd_, buffer, capacity);
            if (n >= 0) return n;
            if (errno == EINTR) continue;
            refuse(IntegrityReason::IoError, std::strerror(errno));
            return -1;
        }
#endif
    }

    // `digest` is empty when the hash backend failed. When `pin` is non-null and the verdict is
    // Ok on a pinnable volume (Windows), the handle the bytes came through moves to *pin.
    void conclude(const std::string& digest, std::uintmax_t expectedSize,
                  std::string_view expectedHash, void** pin) {
        if (size_ != expectedSize) refuse(IntegrityReason::SizeMismatch, "size mismatch");
        else if (digest.empty()) refuse(IntegrityReason::IoError, "sha256 backend failed");
        else if (digest != expectedHash) refuse(IntegrityReason::HashMismatch, "sha256 mismatch");
        else {
            verdict.ok = true;
            verdict.reason = IntegrityReason::Ok;
#if defined(_WIN32)
            if (pin && pinnableVolume(handle_)) {
                *pin = handle_;
                handle_ = nullptr;
            }
#endif
        }
        (void)pin;
        close();
    }

private:
    bool refuse(IntegrityReason reason, std::string detail) {
        verdict.reason = reason;
        verdict.detail = std::move(detail);
        close();
        return false;
    }
    void close() {
#if defined(_WIN32)
        if (handle_) CloseHandle(handle_);
        handle_ = nullptr;
#else
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
#endif
    }
    std::uintmax_t size_ = 0;
#if defined(_WIN32)
    HANDLE handle_ = nullptr;
#else
    int fd_ = -1;
#endif
};

#if defined(_WIN32)
using FileSha256 = PayloadSha256;
#else
struct FileSha256 : Sha256 {
    bool finish(std::array<unsigned char, 32>& out) { out = Sha256::finish(); return true; }
};
#endif

FileVerdict verifyEntry(const fs::path& root, std::string_view rel, std::uintmax_t expectedSize,
                        std::string_view expectedHash, std::uint32_t expectedMode, void** pin) {
    EntryFile file;
    if (!file.open(root, rel, expectedHash, expectedMode, pin != nullptr)) return file.verdict;
    FileSha256 sha;
    std::vector<unsigned char> buffer(kPayloadPieceBytes);
    for (;;) {
        const auto n = file.read(buffer.data(), buffer.size());
        if (n < 0) return file.verdict;
        if (n == 0) break;
        sha.add(buffer.data(), static_cast<std::size_t>(n));
    }
    std::array<unsigned char, 32> digest{};
    file.conclude(sha.finish(digest) ? hex(digest) : std::string(), expectedSize, expectedHash, pin);
    return file.verdict;
}

bool selected(std::string_view kind, VerifyMode mode, std::string_view path,
              const fs::path& executable, std::size_t resourceIndex) {
    if (mode == VerifyMode::Full) return true;
    // Hash nothing: the caller verifies exactly one named row right after this,
    // so re-hashing the whole payload here is pure waste.
    if (mode == VerifyMode::ManifestOnly) return false;
    if (kind == "resource") return mode == VerifyMode::Startup && resourceIndex % 16 == 0;
    if (mode == VerifyMode::Startup)
        return kind == "executable" || kind == "library" || kind == "worker" || kind == "policy";
    if (kind == "worker" || kind == "policy" || kind == "library") return true;
    return kind == "executable" &&
           (executable.empty() || fs::path(std::string(path)).filename() == executable.filename());
}

struct PendingRow {
    std::string path;
    std::string kind;
    std::uintmax_t size = 0;
    std::string sha256;
    std::uint32_t mode = 0;
};

// The manifest fields verification reads, before any of them is trusted.
struct ManifestFields {
    std::string schema, product, keyId;
    std::vector<PendingRow> rows;
};

// Reads a manifest laid out exactly as the release builder writes it: compact JSON, keys in
// sorted order, plain ASCII strings without escapes, plain decimal numbers. Bytes accepted here
// are valid JSON, canonical (parsing and dumping them gives the same bytes back) and carry
// exactly the schema's keys and types, because no other byte sequence matches. Returns false for
// anything else, which says nothing about validity: the caller then takes the JSON parser's
// verdict. Parsing and re-dumping the 7.6 MB, 36k-row manifest took ~0.5 s per check.
class CanonicalScanner {
public:
    explicit CanonicalScanner(std::string_view bytes) : p_(bytes.data()), end_(p_ + bytes.size()) {}

    bool manifest(ManifestFields& out) {
        std::string_view skipped, schema, product, keyId;
        if (!(lit("{\"arch\":") && text(skipped) && lit(",\"created_at\":") && text(skipped) &&
              lit(",\"files\":[")))
            return false;
        if (!lit("]")) {
            do {
                if (!row(out.rows)) return false;
            } while (lit(","));
            if (!lit("]")) return false;
        }
        if (!(lit(",\"key_id\":") && text(keyId) && lit(",\"platform\":") && text(skipped) &&
              lit(",\"product\":") && text(product) && lit(",\"schema\":") && text(schema) &&
              lit(",\"version\":") && text(skipped) && lit("}") && p_ == end_))
            return false;
        out.schema = schema;
        out.product = product;
        out.keyId = keyId;
        return true;
    }

private:
    bool lit(std::string_view want) {
        if (static_cast<std::size_t>(end_ - p_) < want.size() ||
            std::memcmp(p_, want.data(), want.size()) != 0)
            return false;
        p_ += want.size();
        return true;
    }
    bool text(std::string_view& out) {
        if (p_ == end_ || *p_ != '"') return false;
        const char* start = ++p_;
        while (p_ != end_ && *p_ >= 0x20 && *p_ <= 0x7e && *p_ != '"' && *p_ != '\\') ++p_;
        if (p_ == end_ || *p_ != '"') return false;
        out = std::string_view(start, static_cast<std::size_t>(p_ - start));
        ++p_;
        return true;
    }
    // At most 18 digits, so the value always fits; no leading zero, sign, fraction or exponent.
    bool number(std::uint64_t& out) {
        const char* start = p_;
        out = 0;
        while (p_ != end_ && *p_ >= '0' && *p_ <= '9' && p_ - start < 18)
            out = out * 10 + static_cast<std::uint64_t>(*p_++ - '0');
        return p_ != start && (*start != '0' || p_ - start == 1);
    }
    bool row(std::vector<PendingRow>& rows) {
        std::string_view kind, path, sha256;
        std::uint64_t mode = 0, size = 0;
        if (!(lit("{\"kind\":") && text(kind) && lit(",\"mode\":") && number(mode) &&
              lit(",\"path\":") && text(path) && lit(",\"sha256\":") && text(sha256) &&
              lit(",\"size\":") && number(size) && lit("}")) ||
            mode > 0xffffffffu)
            return false;
        rows.push_back({std::string(path), std::string(kind), size, std::string(sha256),
                        static_cast<std::uint32_t>(mode)});
        return true;
    }

    const char* p_;
    const char* end_;
};

bool signedBy(const release::Key& key, const std::string& keyId, std::string_view bytes,
              const std::vector<unsigned char>& signature) {
    std::string signedText(kSchema);
    signedText.push_back('\0');
    signedText += keyId;
    signedText.push_back('\0');
    signedText += bytes;
    std::vector<unsigned char> message(64 + signedText.size()), opened(message.size());
    std::memcpy(message.data(), signature.data(), 64);
    std::memcpy(message.data() + 64, signedText.data(), signedText.size());
    unsigned long long size = 0;
    return crypto_sign_open(opened.data(), &size, message.data(), message.size(),
                            key.publicKey.data()) == 0 &&
           size == signedText.size() &&
           std::memcmp(opened.data(), signedText.data(), signedText.size()) == 0;
}

// Checks everything about a manifest except the files it lists: canonical bytes, schema, trusted
// key, signature, and safe, sorted, unique rows. `rows` gets every row, in manifest order.
IntegrityResult authenticateManifest(const fs::path& root, std::string_view bytes,
                                     std::string_view signatureText, std::vector<PendingRow>& rows) {
    if (root.empty()) return fail(IntegrityReason::RootNotFound, "payload root unavailable");
    ManifestFields fields;
    json j;
    const bool scanned = CanonicalScanner(bytes).manifest(fields);
    if (!scanned) {
        fields = {};
        j = json::parse(bytes, nullptr, false);
        if (j.is_discarded()) return fail(IntegrityReason::InvalidJson, "manifest is not JSON", root);
        if (j.dump(-1, ' ', false, json::error_handler_t::strict) != bytes)
            return fail(IntegrityReason::NonCanonicalManifest, "manifest bytes are not canonical", root);
        if (!exact(j, {"schema", "product", "version", "platform", "arch", "created_at", "key_id",
                       "files"}) ||
            !j["schema"].is_string() || !j["product"].is_string() || !j["key_id"].is_string() ||
            !j["files"].is_array())
            return fail(IntegrityReason::InvalidSchema, "manifest schema invalid", root);
        fields.schema = j["schema"].get<std::string>();
        fields.product = j["product"].get<std::string>();
        fields.keyId = j["key_id"].get<std::string>();
    }
    if (fields.schema != kSchema || fields.product != "Chudware")
        return fail(IntegrityReason::InvalidSchema, "manifest schema invalid", root);
    const auto key = release::findKey(fields.keyId);
    if (!key) return fail(IntegrityReason::UnknownKey, "release key untrusted", root);
    std::vector<unsigned char> signature;
    if (!decode64(signatureText, signature))
        return fail(IntegrityReason::InvalidSignature, "signature encoding invalid", root);
    if (!signedBy(*key, fields.keyId, bytes, signature))
        return fail(IntegrityReason::InvalidSignature, "manifest signature invalid", root);

    bool wellFormed = true;
    if (!scanned) {
        for (const auto& e : j["files"]) {
            if (!exact(e, {"path", "size", "sha256", "mode", "kind"}) || !e["path"].is_string() ||
                !e["size"].is_number_unsigned() || !e["sha256"].is_string() ||
                !e["mode"].is_number_unsigned() || !e["kind"].is_string()) {
                wellFormed = false;  // reported below, after the rows in front of it
                break;
            }
            fields.rows.push_back({e["path"].get<std::string>(), e["kind"].get<std::string>(),
                                   e["size"].get<std::uintmax_t>(), e["sha256"].get<std::string>(),
                                   e["mode"].get<std::uint32_t>()});
        }
    }
    const std::string* previous = nullptr;
    for (const auto& row : fields.rows) {
        if (!safePath(row.path) || (previous && row.path <= *previous))
            return fail(IntegrityReason::UnsafePath, "paths unsafe, duplicated, or unsorted", root);
        previous = &row.path;
        if (row.kind != "executable" && row.kind != "library" && row.kind != "worker" &&
            row.kind != "policy" && row.kind != "resource")
            return fail(IntegrityReason::InvalidSchema, "unknown kind", root);
    }
    if (!wellFormed) return fail(IntegrityReason::InvalidSchema, "file entry invalid", root);
    rows = std::move(fields.rows);
    return {true, IntegrityReason::Ok, root, {}, {}};
}

// Files this long are hashed as one stream each. A lane moves a single file at a fraction of the
// one-stream speed, so a long file in a lane would still be running when all else is done.
constexpr std::uintmax_t kOneStreamBytes = 64u << 20;

// The only library in the payload root that may still be unverified when the engine loads. It is
// long, and neither hostd nor the engine loads it. Every other root program and library is
// verified first whatever its size, so a new or grown one is safe without a change here.
constexpr std::string_view kVerifiedAfterEngineLoad = "libcef.dll";

#ifdef CHUDWARE_SHA256_LANES
// Hash rows eight at a time. next() hands out the next row index, or SIZE_MAX when none is left;
// done(index, verdict) takes each verdict. A lane that finishes its file starts the next one.
class LaneHasher {
public:
    LaneHasher(const fs::path& root, const std::vector<PendingRow>& rows, std::vector<void*>* pins,
               const std::function<std::size_t()>& next,
               const std::function<void(std::size_t, FileVerdict)>& done)
        : root_(root), rows_(rows), pins_(pins), next_(next), done_(done) {}

    void run() {
        const unsigned char* data[sha256_lanes::kLanes];
        for (;;) {
            std::size_t blocks = SIZE_MAX;
            for (std::size_t i = 0; i < sha256_lanes::kLanes; ++i)
                if (ready(i)) blocks = std::min(blocks, (lanes_[i].end - lanes_[i].begin) / 64);
            if (blocks == SIZE_MAX) return;
            for (std::size_t i = 0; i < sha256_lanes::kLanes; ++i) {
                Lane& lane = lanes_[i];
                // An idle lane hashes whatever its buffer holds; its state is reset before use.
                data[i] = lane.row == SIZE_MAX ? lane.buffer.data() : lane.buffer.data() + lane.begin;
                if (lane.row != SIZE_MAX) lane.begin += blocks * 64;
            }
            sha256_lanes::compress(state_, data, blocks);
        }
    }

private:
    struct Lane {
        std::size_t row = SIZE_MAX;  // SIZE_MAX: idle
        EntryFile file;
        std::vector<unsigned char> buffer = std::vector<unsigned char>(kPayloadPieceBytes + 128);
        std::size_t begin = 0, end = 0;
        std::uint64_t total = 0;
        bool padded = false;
    };

    // Leaves lane i holding at least one whole block of its current or a next file.
    bool ready(std::size_t i) {
        Lane& lane = lanes_[i];
        for (;;) {
            if (lane.row == SIZE_MAX && !start(i)) return false;
            if (lane.end - lane.begin >= 64) return true;
            if (lane.padded) {
                finish(i);
                continue;
            }
            if (!fill(lane)) {  // read error: the verdict is already in the file
                done_(lane.row, lane.file.verdict);
                lane.row = SIZE_MAX;
            }
        }
    }

    bool start(std::size_t i) {
        Lane& lane = lanes_[i];
        while ((lane.row = next_()) != SIZE_MAX) {
            const PendingRow& row = rows_[lane.row];
            if (!lane.file.open(root_, row.path, row.sha256, row.mode, pins_ && row.kind != "resource")) {
                done_(lane.row, lane.file.verdict);
                continue;
            }
            static const std::uint32_t kInitial[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                                      0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
            for (int word = 0; word < 8; ++word) state_[word][i] = kInitial[word];
            lane.begin = lane.end = 0;
            lane.total = 0;
            lane.padded = false;
            return true;
        }
        return false;
    }

    // Keeps the partial block, reads until the buffer is full or the file ends, then pads.
    static bool fill(Lane& lane) {
        std::memmove(lane.buffer.data(), lane.buffer.data() + lane.begin, lane.end - lane.begin);
        lane.end -= lane.begin;
        lane.begin = 0;
        while (lane.end < kPayloadPieceBytes) {
            const auto n = lane.file.read(lane.buffer.data() + lane.end, kPayloadPieceBytes - lane.end);
            if (n < 0) return false;
            if (n == 0) {
                const std::uint64_t bits = lane.total * 8;
                lane.buffer[lane.end++] = 0x80;
                while (lane.end % 64 != 56) lane.buffer[lane.end++] = 0;
                for (int shift = 56; shift >= 0; shift -= 8)
                    lane.buffer[lane.end++] = static_cast<unsigned char>(bits >> shift);
                lane.padded = true;
                return true;
            }
            lane.end += static_cast<std::size_t>(n);
            lane.total += static_cast<std::uint64_t>(n);
        }
        return true;
    }

    void finish(std::size_t i) {
        Lane& lane = lanes_[i];
        std::array<unsigned char, 32> digest{};
        for (int word = 0; word < 8; ++word)
            for (int byte = 0; byte < 4; ++byte)
                digest[word * 4 + byte] = static_cast<unsigned char>(state_[word][i] >> (24 - byte * 8));
        const PendingRow& row = rows_[lane.row];
        lane.file.conclude(hex(digest), row.size, row.sha256,
                           pins_ && row.kind != "resource" ? &(*pins_)[lane.row] : nullptr);
        done_(lane.row, lane.file.verdict);
        lane.row = SIZE_MAX;
    }

    const fs::path& root_;
    const std::vector<PendingRow>& rows_;
    std::vector<void*>* const pins_;
    const std::function<std::size_t()>& next_;
    const std::function<void(std::size_t, FileVerdict)>& done_;
    Lane lanes_[sha256_lanes::kLanes];
    std::uint32_t state_[8][sha256_lanes::kLanes] = {};
};
#endif

// Hash the manifest rows listed in `which` across cores, writing each verdict to out[row], so
// the caller still reports the FIRST failure in manifest order however the threads interleave.
// Startup mode covers ~1.5 GB on a packaged install. The largest files start first: one long
// file picked up last would leave the other cores idle until it is done.
// `reusePins` lets a row still pinned by this process skip its hash; `pins`, when non-null,
// collects the pinned handle of every verified non-resource row.
void hashRows(const fs::path& root, const std::vector<PendingRow>& rows,
              std::vector<std::size_t> which, bool reusePins, std::vector<void*>* pins,
              std::vector<FileVerdict>& out) {
    std::stable_sort(which.begin(), which.end(),
                     [&](std::size_t a, std::size_t b) { return rows[a].size > rows[b].size; });
    std::atomic<std::size_t> taken{0};
    const std::function<std::size_t()> next = [&] {
        for (;;) {
            const std::size_t at = taken.fetch_add(1, std::memory_order_relaxed);
            if (at >= which.size()) return SIZE_MAX;
            const std::size_t i = which[at];
#if defined(_WIN32)
            const PendingRow& row = rows[i];
            if (reusePins && unchangedSincePinned(root, row.path, row.size, row.sha256)) {
                out[i] = {true, IntegrityReason::Ok, row.path, "unchanged since pinned"};
                continue;
            }
#else
            (void)reusePins;
#endif
            return i;
        }
    };
    const std::function<void(std::size_t, FileVerdict)> done =
        [&](std::size_t i, FileVerdict v) { out[i] = std::move(v); };
    const auto drain = [&] {
        const auto one = [&](std::size_t i) {
            const PendingRow& row = rows[i];
            out[i] = verifyEntry(root, row.path, row.size, row.sha256, row.mode,
                                 pins && row.kind != "resource" ? &(*pins)[i] : nullptr);
        };
#ifdef CHUDWARE_SHA256_LANES
        if (sha256_lanes::usable()) {
            // Rows come largest first, so only the first ones handed out can be long.
            std::size_t held = next();
            for (; held != SIZE_MAX && rows[held].size >= kOneStreamBytes; held = next()) one(held);
            if (held == SIZE_MAX) return;
            const std::function<std::size_t()> resumed = [&] {
                return held != SIZE_MAX ? std::exchange(held, SIZE_MAX) : next();
            };
            std::make_unique<LaneHasher>(root, rows, pins, resumed, done)->run();
            return;
        }
#endif
        for (std::size_t i = next(); i != SIZE_MAX; i = next()) one(i);
    };
    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    const std::size_t workers = std::min<std::size_t>(which.size(), std::min(hw, 8u));
    std::vector<std::thread> pool;
    for (std::size_t t = 1; t < workers; ++t) pool.emplace_back(drain);
    drain();
    for (auto& t : pool) t.join();
}
}

fs::path installedPayloadRoot(const fs::path& executable){fs::path p=executable.lexically_normal();
#if defined(__APPLE__)
// Walk up to the enclosing .app. Stop when parent_path() stops changing: for an
// absolute path it converges on "/" and NEVER becomes empty, so the obvious
// `q=q.parent_path()` loop spins forever for any executable that is not inside
// a bundle -- every unbundled layout, and the reason host test_security burned
// its entire ctest timeout on macOS with no output.
for(fs::path q=p.parent_path();!q.empty();){if(q.extension()==".app")return q;fs::path next=q.parent_path();if(next==q)break;q=std::move(next);}
#elif defined(__linux__)
auto q=p.parent_path();if(q.filename()=="bin"&&q.parent_path().filename()=="usr")return q.parent_path().parent_path();
#endif
return p.parent_path();}

FileVerdict verifyManifestEntry(const fs::path& root,std::string_view rel,std::uintmax_t expectedSize,std::string_view expectedHash,std::uint32_t expectedMode){return verifyEntry(root,rel,expectedSize,expectedHash,expectedMode,nullptr);}

#ifndef CHUDWARE_DEVELOPER_BUILD
namespace {
struct ManifestRow {
    std::string kind, sha256;
    std::uintmax_t size = 0;
    std::uint32_t mode = 0;
};

// The last manifest this process authenticated, kept with its exact bytes. Each worker
// spawn, fillet and client connect checks ONE row, and authenticating the whole manifest
// for each (parse, canonical re-dump, Ed25519 over every byte) cost ~0.2 s and ~60 MB
// once the manifest listed the bundled Python runtime's 35k files. The file is still read
// every time and reused only when byte-for-byte what was authenticated, so a changed or
// re-signed manifest is authenticated afresh.
struct AuthenticatedManifest {
    std::mutex mutex;
    fs::path root;
    std::string bytes, signature;
    std::map<std::string, ManifestRow, std::less<>> rows;  // empty: nothing cached
};

bool findAuthenticatedRow(const fs::path& executable, std::string_view relativePath,
                          std::string_view expectedKind, FileVerdict& out, ManifestRow& found) {
    const fs::path root = installedPayloadRoot(executable);
    std::string bytes, signature;
    if (!readFile(root / "payload-manifest.v1.json", bytes, 16 * 1024 * 1024)) {
        out.reason = IntegrityReason::ManifestMissing; out.detail = "manifest unreadable"; return false;
    }
    if (!readFile(root / "payload-manifest.v1.sig", signature, 256)) {
        out.reason = IntegrityReason::SignatureMissing; out.detail = "signature unreadable"; return false;
    }
    static auto* cache = new AuthenticatedManifest;
    std::lock_guard<std::mutex> lock(cache->mutex);
    if (cache->rows.empty() || cache->root != root || cache->bytes != bytes ||
        cache->signature != signature) {
        std::vector<PendingRow> listed;
        const auto authenticated = authenticateManifest(root, bytes, signature, listed);
        if (!authenticated.ok) {
            out.reason = authenticated.reason; out.detail = authenticated.detail; return false;
        }
        // Authentication rejected unsorted or duplicate paths, so each path is one row.
        std::map<std::string, ManifestRow, std::less<>> rows;
        for (auto& row : listed)
            rows.emplace_hint(rows.end(), std::move(row.path),
                              ManifestRow{std::move(row.kind), std::move(row.sha256), row.size, row.mode});
        cache->root = root;
        cache->bytes = std::move(bytes);
        cache->signature = std::move(signature);
        cache->rows = std::move(rows);
    }
    const auto it = cache->rows.find(relativePath);
    if (it == cache->rows.end()) {
        out.reason = IntegrityReason::MissingFile; out.detail = "path is not manifest-owned"; return false;
    }
    if (it->second.kind != expectedKind) {
        out.reason = IntegrityReason::InvalidSchema; out.detail = "manifest kind mismatch"; return false;
    }
    found = it->second;
    return true;
}
}  // namespace
#endif

FileVerdict verifyInstalledManifestEntry(const fs::path& executable,
                                         std::string_view relativePath,
                                         std::string_view expectedKind) {
    FileVerdict out{false, IntegrityReason::IoError, std::string(relativePath), {}};
#ifdef CHUDWARE_DEVELOPER_BUILD
    out.ok = true;
    out.reason = IntegrityReason::DeveloperBuild;
    out.detail = "developer build";
    return out;
#else
    ManifestRow row;
    if (!findAuthenticatedRow(executable, relativePath, expectedKind, out, row)) return out;
    return verifyManifestEntry(installedPayloadRoot(executable), relativePath, row.size, row.sha256,
                               row.mode);
#endif
}

namespace {
template <typename VerifyHeld>
FileVerdict verifyInstalledManifestHeld(const fs::path& executable,
                                        std::string_view relativePath,
                                        std::string_view expectedKind,
                                        VerifyHeld&& verifyHeld) {
    FileVerdict out{false, IntegrityReason::IoError, std::string(relativePath), {}};
#ifdef CHUDWARE_DEVELOPER_BUILD
    out.ok = true;
    out.reason = IntegrityReason::DeveloperBuild;
    return out;
#else
    ManifestRow row;
    if (!findAuthenticatedRow(executable, relativePath, expectedKind, out, row)) return out;
    return verifyHeld(row.size, row.sha256, row.mode);
#endif
}
}

#if defined(_WIN32)
FileVerdict verifyInstalledManifestHandle(const fs::path& executable,
                                          std::string_view relativePath,
                                          std::string_view expectedKind,
                                          void* fileHandle) {
    return verifyInstalledManifestHeld(executable, relativePath, expectedKind,
        [&](std::uintmax_t expectedSize, const std::string& expectedHash, std::uint32_t) {
            FileVerdict v{false, IntegrityReason::IoError, std::string(relativePath), {}};
            HANDLE h = static_cast<HANDLE>(fileHandle); BY_HANDLE_FILE_INFORMATION st{};
            if (!h || h == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(h, &st) ||
                (st.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
                v.reason = IntegrityReason::SymlinkRejected; v.detail = "not regular non-reparse file"; return v;
            }
            LARGE_INTEGER zero{}; SetFilePointerEx(h, zero, nullptr, FILE_BEGIN);
            PayloadSha256 sha; unsigned char buf[65536]; DWORD n = 0;
            while (ReadFile(h, buf, sizeof buf, &n, nullptr) && n) sha.add(buf, n);
            const std::uintmax_t size = (static_cast<std::uintmax_t>(st.nFileSizeHigh) << 32) | st.nFileSizeLow;
            if (size != expectedSize) { v.reason = IntegrityReason::SizeMismatch; v.detail = "size mismatch"; return v; }
            std::array<unsigned char, 32> digest{};
            if (!sha.finish(digest)) { v.reason = IntegrityReason::IoError; v.detail = "sha256 backend failed"; return v; }
            if (hex(digest) != expectedHash) { v.reason = IntegrityReason::HashMismatch; v.detail = "sha256 mismatch"; return v; }
            v.ok = true; v.reason = IntegrityReason::Ok; return v;
        });
}

namespace {
// The files verifyInstalledManifestHandleOnce has verified, by (executable, path, kind), each
// with the handle kept on it. The handle reads, so share modes apply to it, and never shares
// write: from the moment the file was verified no process can open it for writing, and NTFS
// refuses that deny-write open while a user-writable mapping of the file exists, so the file
// keeps the bytes that were verified. A later handle that names the same file -- same volume,
// same 128-bit file ID, read live from both handles -- therefore has those bytes. The handle
// shares delete, so the file can still be renamed away and replaced; the replacement has
// another ID and is checked in full. Kept in this process's memory only.
struct VerifiedOnce {
    std::mutex mutex;
    std::map<std::tuple<std::wstring, std::string, std::string>, HANDLE> files;
};
// Never destroyed: a fillet may still be starting its worker while statics are torn down.
VerifiedOnce& verifiedOnce() { static auto* once = new VerifiedOnce; return *once; }
}  // namespace

FileVerdict verifyInstalledManifestHandleOnce(const fs::path& executable,
                                              std::string_view relativePath,
                                              std::string_view expectedKind,
                                              void* fileHandle) {
    const HANDLE h = static_cast<HANDLE>(fileHandle);
    if (!h || h == INVALID_HANDLE_VALUE)
        return verifyInstalledManifestHandle(executable, relativePath, expectedKind, h);
    const auto key = std::make_tuple(executable.lexically_normal().wstring(),
                                     std::string(relativePath), std::string(expectedKind));
    auto& once = verifiedOnce();
    // Held across a first check too, so concurrent fillets verify the worker once, not each.
    std::lock_guard<std::mutex> lock(once.mutex);
    const auto it = once.files.find(key);
    if (it != once.files.end() && sameFile(it->second, h))
        return {true, IntegrityReason::Ok, std::string(relativePath),
                "verified earlier in this process"};
    FileVerdict v =
        verifyInstalledManifestHandle(executable, relativePath, expectedKind, fileHandle);
    // Developer builds verify nothing, and keep nothing open over a binary being rebuilt.
    if (!v.ok || v.reason != IntegrityReason::Ok || !pinnableVolume(h)) return v;
    // The caller's handle denies writing, renaming and deleting, so the path still names the
    // file just verified: keep a handle of our own on it.
    const fs::path path = installedPayloadRoot(executable) / fs::path(std::string(relativePath));
    const HANDLE kept = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (kept == INVALID_HANDLE_VALUE) return v;
    if (!sameFile(kept, h)) {
        CloseHandle(kept);
        return v;
    }
    HANDLE& slot = once.files[key];
    if (slot) CloseHandle(slot);
    slot = kept;
    return v;
}
#else
FileVerdict verifyInstalledManifestFd(const fs::path& executable,
                                      std::string_view relativePath,
                                      std::string_view expectedKind,
                                      int fd) {
    return verifyInstalledManifestHeld(executable, relativePath, expectedKind,
        [&](std::uintmax_t expectedSize, const std::string& expectedHash, std::uint32_t expectedMode) {
            FileVerdict v{false, IntegrityReason::IoError, std::string(relativePath), {}};
            struct stat st{};
            if (fd < 0 || ::fstat(fd, &st) || !S_ISREG(st.st_mode)) { v.reason = IntegrityReason::NotRegularFile; return v; }
            if (expectedMode && (static_cast<std::uint32_t>(st.st_mode) & 0777) != expectedMode) { v.reason = IntegrityReason::ModeMismatch; return v; }
            if (::lseek(fd, 0, SEEK_SET) < 0) { v.reason = IntegrityReason::IoError; return v; }
            Sha256 sha; unsigned char buf[65536];
            for (;;) { ssize_t n = ::read(fd, buf, sizeof buf); if (n > 0) sha.add(buf, n); else if (!n) break; else if (errno != EINTR) { v.reason = IntegrityReason::IoError; return v; } }
            if (static_cast<std::uintmax_t>(st.st_size) != expectedSize) { v.reason = IntegrityReason::SizeMismatch; return v; }
            if (hex(sha.finish()) != expectedHash) { v.reason = IntegrityReason::HashMismatch; return v; }
            v.ok = true; v.reason = IntegrityReason::Ok; return v;
        });
}
#endif

namespace {
#if defined(_WIN32)
// Adopt the handles one pinned verification collected, replacing any earlier pins, or
// release them all when the verification failed.
void publishPins(const fs::path& root, const std::vector<PendingRow>& rows,
                 const std::vector<void*>& handles, bool ok) {
    std::map<std::string, PinnedRow> adopted;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (!handles[i]) continue;
        if (ok) adopted[rows[i].path] = {static_cast<HANDLE>(handles[i]), rows[i].size, rows[i].sha256};
        else CloseHandle(static_cast<HANDLE>(handles[i]));
    }
    if (!ok) return;
    auto& pins = payloadPins();
    std::lock_guard<std::mutex> lock(pins.mutex);
    for (auto& [path, row] : pins.rows) CloseHandle(row.handle);
    pins.root = root;
    pins.rows = std::move(adopted);
}
#endif

IntegrityResult verifyBytes(const fs::path& root, std::string_view manifestBytes,
                            std::string_view signatureBytes, VerifyMode mode,
                            const fs::path& executable, bool pin,
                            const std::function<void()>& rootFilesVerified = {}) {
    std::vector<PendingRow> all, rows;
    IntegrityResult result = authenticateManifest(root, manifestBytes, signatureBytes, all);
    if (!result.ok) return result;
    std::size_t resources = 0;
    for (auto& row : all) {
        const std::size_t index = resources;
        if (row.kind == "resource") ++resources;
        if (selected(row.kind, mode, row.path, executable, index)) rows.push_back(std::move(row));
    }
#if defined(_WIN32)
    if ((mode == VerifyMode::Startup || mode == VerifyMode::ProtectedOperation) && !rows.empty() &&
        insideOwnPackage(root)) {
        rows.clear();
        result.detail = "files verified by Windows package content enforcement";
    }
#endif
    // Only a ProtectedOperation check may reuse pins: Full and Startup always re-read.
    std::vector<void*> held(pin ? rows.size() : 0);
    std::vector<FileVerdict> verdicts(rows.size());
    std::vector<std::size_t> which(rows.size());
    std::iota(which.begin(), which.end(), std::size_t{0});
    const bool reusePins = mode == VerifyMode::ProtectedOperation;
    if (rootFilesVerified) {
        const auto rest = std::stable_partition(which.begin(), which.end(), [&](std::size_t i) {
            return rows[i].kind != "resource" && rows[i].path.find('/') == std::string::npos &&
                   rows[i].path != kVerifiedAfterEngineLoad;
        });
        const std::vector<std::size_t> first(which.begin(), rest);
        which.erase(which.begin(), rest);
        hashRows(root, rows, first, reusePins, pin ? &held : nullptr, verdicts);
        if (std::all_of(first.begin(), first.end(), [&](std::size_t i) { return verdicts[i].ok; }))
            rootFilesVerified();
    }
    hashRows(root, rows, std::move(which), reusePins, pin ? &held : nullptr, verdicts);
    for (const auto& v : verdicts) {
        result.files.push_back(v);
        if (!v.ok) {
            result.ok = false;
            result.reason = v.reason;
            result.detail = v.path + ": " + v.detail;
            break;
        }
    }
#if defined(_WIN32)
    if (pin) publishPins(root, rows, held, result.ok);
#endif
    return result;
}
IntegrityResult verifyFiles(const fs::path& root,const fs::path& manifest,const fs::path& signature,VerifyMode mode,const fs::path& executable,bool pin,const std::function<void()>& rootFilesVerified={}){std::string bytes,sigText;if(root.empty())return fail(IntegrityReason::RootNotFound,"payload root unavailable");if(!readFile(manifest,bytes,16*1024*1024))return fail(IntegrityReason::ManifestMissing,"manifest unreadable",root);if(!readFile(signature,sigText,256))return fail(IntegrityReason::SignatureMissing,"signature unreadable",root);return verifyBytes(root,bytes,sigText,mode,executable,pin,rootFilesVerified);}
}
IntegrityResult verifyPayloadManifestBytes(const fs::path& root,std::string_view manifestBytes,std::string_view signatureBytes,VerifyMode mode,const fs::path& executable){return verifyBytes(root,manifestBytes,signatureBytes,mode,executable,false);}
IntegrityResult verifyPayloadManifest(const fs::path& root,const fs::path& manifest,const fs::path& signature,VerifyMode mode,const fs::path& executable){return verifyFiles(root,manifest,signature,mode,executable,false);}
IntegrityResult verifyInstalledPayload(const fs::path& exe,VerifyMode mode){
#ifdef CHUDWARE_DEVELOPER_BUILD
return {true,IntegrityReason::DeveloperBuild,installedPayloadRoot(exe),"developer build",{}};
#else
auto root=installedPayloadRoot(exe);return verifyPayloadManifest(root,root/"payload-manifest.v1.json",root/"payload-manifest.v1.sig",mode,exe);
#endif
}
#if defined(_WIN32)
IntegrityResult verifyPayloadManifestPinned(const fs::path& root,const fs::path& manifest,const fs::path& signature,const fs::path& executable,const std::function<void()>& rootFilesVerified){return verifyFiles(root,manifest,signature,VerifyMode::Startup,executable,true,rootFilesVerified);}
IntegrityResult verifyInstalledPayloadPinned(const fs::path& exe,const std::function<void()>& rootFilesVerified){
#ifdef CHUDWARE_DEVELOPER_BUILD
if(rootFilesVerified)rootFilesVerified();
return {true,IntegrityReason::DeveloperBuild,installedPayloadRoot(exe),"developer build",{}};
#else
auto root=installedPayloadRoot(exe);return verifyPayloadManifestPinned(root,root/"payload-manifest.v1.json",root/"payload-manifest.v1.sig",exe,rootFilesVerified);
#endif
}
#endif
const char* integrityReasonName(IntegrityReason r)noexcept{switch(r){case IntegrityReason::Ok:return"ok";case IntegrityReason::DeveloperBuild:return"developer_build";case IntegrityReason::RootNotFound:return"root_not_found";case IntegrityReason::ManifestMissing:return"manifest_missing";case IntegrityReason::SignatureMissing:return"signature_missing";case IntegrityReason::IoError:return"io_error";case IntegrityReason::InvalidJson:return"invalid_json";case IntegrityReason::NonCanonicalManifest:return"noncanonical_manifest";case IntegrityReason::InvalidSchema:return"invalid_schema";case IntegrityReason::UnknownKey:return"unknown_key";case IntegrityReason::InvalidSignature:return"invalid_signature";case IntegrityReason::UnsafePath:return"unsafe_path";case IntegrityReason::MissingFile:return"missing_file";case IntegrityReason::NotRegularFile:return"not_regular_file";case IntegrityReason::SymlinkRejected:return"symlink_rejected";case IntegrityReason::SizeMismatch:return"size_mismatch";case IntegrityReason::HashMismatch:return"hash_mismatch";case IntegrityReason::ModeMismatch:return"mode_mismatch";}return"unknown";}

std::string payloadSha256Hex(std::string_view bytes, bool portable) {
    // Piece sizes straddle the 64-byte block and the 64 KiB read chunk, so buffering
    // across add() calls is exercised, not just one-shot hashing.
    static const std::size_t kPieces[] = {1, 63, 64, 65, 1000, 65536, 65537};
    const auto feed = [&](auto& sha) {
        const auto* p = reinterpret_cast<const unsigned char*>(bytes.data());
        for (std::size_t off = 0, i = 0; off < bytes.size(); ++i) {
            const std::size_t take = std::min(kPieces[i % std::size(kPieces)], bytes.size() - off);
            sha.add(p + off, take);
            off += take;
        }
    };
#if defined(_WIN32)
    if (!portable) {
        PayloadSha256 sha;
        if (!sha.usesCng()) return {};
        feed(sha);
        std::array<unsigned char, 32> d{};
        return sha.finish(d) ? hex(d) : std::string();
    }
#else
    (void)portable;
#endif
    Sha256 sha;
    feed(sha);
    return hex(sha.finish());
}
} // namespace chudware::security
