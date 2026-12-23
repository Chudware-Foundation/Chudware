#include "security/integrity.h"
#include "security/release_keys.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <chrono>
#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
namespace fs = std::filesystem;
using namespace chudware::security;
static void require(bool v,const char*m){if(!v){std::cerr<<"FAILED: "<<m<<'\n';std::exit(1);}}
static void put(const fs::path&p,std::string_view s){fs::create_directories(p.parent_path());std::ofstream(p,std::ios::binary).write(s.data(),s.size());}
#if defined(CHUDWARE_DEVELOPER_BUILD)
#include <cstring>
#include <vector>
#if defined(_WIN32)
#include <windows.h>
#endif
#include <nlohmann/json.hpp>
extern "C" {
#include "util/tweetnacl.h"
}
// The canonical payload manifest over (path, kind, bytes) rows.
static std::string manifestBytes(const std::vector<std::array<std::string,3>>& rows){
    nlohmann::json files=nlohmann::json::array();
    for(const auto& r:rows)files.push_back({{"path",r[0]},{"kind",r[1]},{"size",r[2].size()},
                                           {"sha256",payloadSha256Hex(r[2],true)},{"mode",0u}});
    return nlohmann::json{{"schema","chudware-payload-v1"},{"product","Chudware"},
        {"version","0.0.0"},{"platform","windows"},{"arch","x86_64"},
        {"created_at","2026-12-10T00:00:00Z"},{"key_id","dev-test-v1"},{"files",files}}.dump();
}
// The signature file for `bytes` by the developer-only dev-test-v1 key (seed 00..1f).
static std::string devSignature(const std::string& bytes){
    unsigned char sk[64];for(int i=0;i<32;++i)sk[i]=static_cast<unsigned char>(i);
    std::memcpy(sk+32,release::findKey("dev-test-v1")->publicKey.data(),32);
    std::string pre="chudware-payload-v1";pre.push_back('\0');pre+="dev-test-v1";pre.push_back('\0');pre+=bytes;
    std::vector<unsigned char> sm(pre.size()+64);unsigned long long n=0;
    crypto_sign(sm.data(),&n,reinterpret_cast<const unsigned char*>(pre.data()),pre.size(),sk);
    static const char* k="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string b64;for(int i=0;i<64;i+=3){const unsigned v=(sm[i]<<16)|((i+1<64?sm[i+1]:0)<<8)|(i+2<64?sm[i+2]:0);
        b64+=k[(v>>18)&63];b64+=k[(v>>12)&63];b64+=i+1<64?k[(v>>6)&63]:'=';b64+=i+2<64?k[v&63]:'=';}
    return b64+"\n";
}
// The canonical layout is read by a scanner of its own and every other layout by the JSON
// parser. Whichever reads it, the verdict on a correctly signed manifest must be the same.
static void manifestLayouts(const fs::path& root){
    const auto check=[&](const std::string& bytes){return verifyPayloadManifestBytes(root,bytes,devSignature(bytes),VerifyMode::Full);};
    const auto edited=[](std::string bytes,std::string_view from,std::string_view to){
        const auto at=bytes.find(from);require(at!=bytes.npos,"edited text is in the manifest");return bytes.replace(at,from.size(),to);};
    const std::vector<std::array<std::string,3>> rows={{"a.dll","library","LIBRARY"},{"res/b.txt","resource","TEXT"},{"res/c.txt","resource",""}};
    auto accented=rows;accented.push_back({"res/\xc3\xa9.txt","resource","ACCENT"});
    for(const auto& r:rows)put(root/r[0],r[2]);
    const std::string plain=manifestBytes(rows);
    const auto ok=check(plain);require(ok.ok&&ok.files.size()==3&&ok.files[2].path=="res/c.txt","canonical manifest accepted");
    require(check(manifestBytes({})).ok,"canonical manifest without files accepted");
    // A name outside ASCII is still canonical: the parser reads it and reaches the file check.
    const auto parsed=check(manifestBytes(accented));
    require(parsed.files.size()==4&&parsed.files[2].ok,"canonical manifest with a non-ASCII path is read");
    require(verifyPayloadManifestBytes(root,plain,devSignature(plain+" "),VerifyMode::Full).reason==IntegrityReason::InvalidSignature,"signature over other bytes rejected");
    struct Case{const char* from;const char* to;IntegrityReason reason;};
    static const Case kCases[]={
        {"{\"arch\"","{ \"arch\"",IntegrityReason::NonCanonicalManifest},{"\"mode\":0","\"mode\":00",IntegrityReason::InvalidJson},
        {"\"mode\":0","\"mode\":-1",IntegrityReason::InvalidSchema},{"\"mode\":0","\"mode\":0.5",IntegrityReason::InvalidSchema},
        {"\"mode\":0","\"mode\":\"0\"",IntegrityReason::InvalidSchema},{"\"mode\":0,","",IntegrityReason::InvalidSchema},
        {"\"size\":7}","\"size\":7,\"z\":1}",IntegrityReason::InvalidSchema},{"\"size\":7","\"size\":8",IntegrityReason::SizeMismatch},
        {"\"size\":7","\"size\":18446744073709551615",IntegrityReason::SizeMismatch},{"\"library\"","\"other\"",IntegrityReason::InvalidSchema},
        {"a.dll","../a.dll",IntegrityReason::UnsafePath},{"a.dll","./a.dll",IntegrityReason::UnsafePath},{"a.dll","/a.dll",IntegrityReason::UnsafePath},
        {"a.dll","a\\\\b.dll",IntegrityReason::UnsafePath},{"a.dll","z.dll",IntegrityReason::UnsafePath},{"res/b.txt","res/c.txt",IntegrityReason::UnsafePath},
        {"dev-test-v1","dev-test-v2",IntegrityReason::UnknownKey},{"\"Chudware\"","\"Other\"",IntegrityReason::InvalidSchema},
        {"\"x86_64\"","1",IntegrityReason::Ok},{"\"0.0.0\"}","\"0.0.0\"",IntegrityReason::InvalidJson},{"\"0.0.0\"}","\"0.0.0\"}\n",IntegrityReason::NonCanonicalManifest}};
    for(const auto& c:kCases){const auto got=check(edited(plain,c.from,c.to));
        if(got.reason!=c.reason)std::cerr<<c.from<<" -> "<<c.to<<": "<<integrityReasonName(got.reason)<<'\n';
        require(got.reason==c.reason,"edited manifest verdict");}
}
// The first and last byte of a file, its middle, and both sides of each boundary between the pieces it is read in.
static std::vector<std::size_t> changedPlaces(std::size_t size){
    std::vector<std::size_t> places={0,size/2,size-1};
    for(std::size_t edge=kPayloadPieceBytes;edge<size&&edge<=2*kPayloadPieceBytes;edge+=kPayloadPieceBytes){places.push_back(edge-1);places.push_back(edge);}
    return places;
}
// Files of every awkward length at once, so CPUs that hash several files side by side refill,
// pad and finish lanes in all combinations. The expected digests come from the portable hasher.
static void manyFiles(const fs::path& root){
    std::vector<std::array<std::string,3>> rows;std::uint32_t x=0x2545F491u;
    const std::size_t sizes[]={0,1,55,56,63,64,65,119,120,127,128,4096,65471,65472,65535,65536,65537,65599,65600,131072,200001,1048583,
        kPayloadPieceBytes-65,kPayloadPieceBytes-1,kPayloadPieceBytes,kPayloadPieceBytes+1,2*kPayloadPieceBytes+7};
    for(int copy=0;copy<3;++copy)for(const std::size_t size:sizes){
        std::string bytes(size,'\0');for(auto& c:bytes){x^=x<<13;x^=x>>17;x^=x<<5;c=static_cast<char>(x);}
        char name[32];std::snprintf(name,sizeof name,"many/f%03zu.bin",rows.size());rows.push_back({name,"library",bytes});}
    for(const auto& r:rows)put(root/r[0],r[2]);
    const std::string bytes=manifestBytes(rows),signature=devSignature(bytes);
    const auto check=[&]{return verifyPayloadManifestBytes(root,bytes,signature,VerifyMode::Startup);};
    auto got=check();if(!got.ok)std::cerr<<got.detail<<'\n';
    require(got.ok&&got.files.size()==rows.size(),"files of every length verify together");
    for(std::size_t i=0;i<rows.size();++i)require(got.files[i].path==rows[i][0],"verdicts stay in manifest order");
    // One flipped bit in any one file, at its start, middle or end, is reported for that file.
    for(std::size_t i=1;i<rows.size();i+=5){const std::string& good=rows[i][2];if(good.empty())continue;
        for(const std::size_t at:changedPlaces(good.size())){std::string bad=good;bad[at]=static_cast<char>(bad[at]^1);put(root/rows[i][0],bad);
            got=check();require(!got.ok&&got.reason==IntegrityReason::HashMismatch&&got.files.back().path==rows[i][0],"changed file found among many");}
        put(root/rows[i][0],good.substr(0,good.size()-1));got=check();
        require(!got.ok&&got.reason==IntegrityReason::SizeMismatch&&got.files.back().path==rows[i][0],"shortened file found among many");
        put(root/rows[i][0],good);}
    put(root/rows[40][0],rows[40][2]+"x");fs::remove(root/rows[50][0]);got=check();
    require(got.reason==IntegrityReason::SizeMismatch&&got.files.back().path==rows[40][0],"the first failure in manifest order is reported");
    put(root/rows[40][0],rows[40][2]);got=check();
    require(got.reason==IntegrityReason::MissingFile&&got.files.back().path==rows[50][0],"missing file found among many");
}
#if defined(_WIN32)
// manifestBytes(rows) and its signature, written as manifest/signature.
static void signedManifest(const fs::path& manifest,const fs::path& signature,
                           const std::vector<std::array<std::string,3>>& rows){
    const std::string bytes=manifestBytes(rows);put(manifest,bytes);put(signature,devSignature(bytes));
}
static bool writeOpenRefused(const fs::path& p){
    const HANDLE h=CreateFileW(p.c_str(),GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,0,nullptr);
    if(h!=INVALID_HANDLE_VALUE){CloseHandle(h);return false;}
    return GetLastError()==ERROR_SHARING_VIOLATION;
}
static bool allPinned(const IntegrityResult& r){
    for(const auto& f:r.files)if(f.detail!="unchanged since pinned")return false;
    return !r.files.empty();
}
// hostd pins what its startup check verified so worker/agent spawns skip re-hashing
// ~1 GB. The pin must keep tamper detection intact: pinned bytes cannot change, and
// anything a pin cannot vouch for is hashed and fails closed.
static void pinnedPayload(const fs::path& root){
    const fs::path m=root/"payload-manifest.v1.json",sig=root/"payload-manifest.v1.sig",exe=root/"chudware-hostd.exe";
    const std::vector<std::array<std::string,3>> rows={{"chudware-hostd.exe","executable","HOSTD"},
        {"lib/core.dll","library","CORE-LIBRARY"},{"res/a.txt","resource","RESOURCE"},
        {"worker/chudware-worker.exe","worker","WORKER-BINARY"}};
    for(const auto& r:rows)put(root/r[0],r[2]);
    signedManifest(m,sig,rows);
    // A user-writable mapping outlives its file handle; NTFS still refuses the
    // deny-write open, so a pin can never be taken over bytes someone can still change.
    {const HANDLE w=CreateFileW((root/"lib/core.dll").c_str(),GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,0,nullptr);
     require(w!=INVALID_HANDLE_VALUE,"open library for a writable mapping");
     const HANDLE map=CreateFileMappingW(w,nullptr,PAGE_READWRITE,0,0,nullptr);void* view=map?MapViewOfFile(map,FILE_MAP_WRITE,0,0,0):nullptr;
     require(view!=nullptr,"writable view of the library");CloseHandle(map);CloseHandle(w);
     require(!verifyPayloadManifestPinned(root,m,sig,exe).ok,"a live writable mapping blocks pinning");
     UnmapViewOfFile(view);}
    int early=0;
    const auto pinned=verifyPayloadManifestPinned(root,m,sig,exe,[&]{++early;
        require(writeOpenRefused(exe),"files in the payload root are held before the callback");});
    require(early==1,"the callback runs once the payload root's own files pass");
    if(!pinned.ok)std::cerr<<pinned.detail<<" reason="<<integrityReasonName(pinned.reason)<<'\n';
    require(pinned.ok,"pinned startup verification");
    require(writeOpenRefused(root/"worker/chudware-worker.exe")&&writeOpenRefused(root/"lib/core.dll")&&writeOpenRefused(exe),"pinned rows refuse write opens");
    require(!writeOpenRefused(root/"res/a.txt"),"resources are not pinned");
    auto spawn=verifyPayloadManifest(root,m,sig,VerifyMode::ProtectedOperation,exe);
    require(spawn.ok&&spawn.files.size()==3&&allPinned(spawn),"spawn check reuses every pinned row");
    // A damaged program in the payload root never reaches the callback; damage elsewhere does not stop it.
    const fs::path damaged=root/"damaged";
    for(const auto& r:rows)put(damaged/r[0],r[2]);
    put(damaged/"chudware-hostd.exe","HOSTX");
    require(!verifyPayloadManifestPinned(damaged,m,sig,exe,[&]{++early;}).ok&&early==1,"no callback after a failed root file");
    put(damaged/"chudware-hostd.exe","HOSTD");put(damaged/"lib/core.dll","CORE-LIBRARX");
    require(!verifyPayloadManifestPinned(damaged,m,sig,exe,[&]{++early;}).ok&&early==2,"a later failure still fails the payload");
    const auto full=verifyPayloadManifest(root,m,sig,VerifyMode::Full,exe);
    require(full.ok,"full verification");for(const auto& f:full.files)require(f.detail.empty(),"full verification never reuses pins");
    // Pins share delete, so the path can be re-pointed; the new file is hashed.
    require(MoveFileExW((root/"worker/chudware-worker.exe").c_str(),(root/"worker/old.exe").c_str(),0)!=0,"pinned worker can be renamed away");
    put(root/"worker/chudware-worker.exe","WORKER-BINARZ");
    spawn=verifyPayloadManifest(root,m,sig,VerifyMode::ProtectedOperation,exe);
    require(!spawn.ok&&spawn.reason==IntegrityReason::HashMismatch,"replaced worker is re-hashed and rejected");
    put(root/"worker/chudware-worker.exe","WORKER-BINARY");
    spawn=verifyPayloadManifest(root,m,sig,VerifyMode::ProtectedOperation,exe);
    require(spawn.ok&&spawn.files.size()==3,"identical replacement accepted");
    for(const auto& f:spawn.files)require((f.path=="worker/chudware-worker.exe")==f.detail.empty(),"only the replaced row is re-hashed");
    // A pin vouches only for the digest it verified: a manifest row expecting other bytes is hashed.
    auto changed=rows;changed[1][2]="CORE-LIBRARX";signedManifest(root/"other.json",root/"other.sig",changed);
    spawn=verifyPayloadManifest(root,root/"other.json",root/"other.sig",VerifyMode::ProtectedOperation,exe);
    require(!spawn.ok&&spawn.reason==IntegrityReason::HashMismatch,"pin never vouches for a different manifest digest");
    // Size never defers a root library: one too long for the hash lanes is still checked before the
    // callback. Only the files named in integrity.cpp are left for afterwards. Last here, because a passing payload replaces the pins.
    const std::string big((64u<<20)+1,'L');std::string bigTampered=big;bigTampered.back()='X';
    const auto longFile=[&](const char* name,const std::string& onDisk){
        const fs::path dir=root/"long"/name,lm=dir/"payload-manifest.v1.json",ls=dir/"payload-manifest.v1.sig";
        put(dir/"chudware-hostd.exe","HOSTD");put(dir/name,onDisk);
        std::vector<std::array<std::string,3>> listed={{"chudware-hostd.exe","executable","HOSTD"},{name,"library",big}};
        std::sort(listed.begin(),listed.end());signedManifest(lm,ls,listed);
        int calls=0;const bool ok=verifyPayloadManifestPinned(dir,lm,ls,dir/"chudware-hostd.exe",[&]{++calls;}).ok;
        return std::pair<bool,int>(ok,calls);};
    require(longFile("engine.dll",big)==std::pair<bool,int>(true,1),"an intact long root library passes");
    require(longFile("engine2.dll",bigTampered)==std::pair<bool,int>(false,0),"no callback after a tampered long root library");
    // The same for files of a few pieces and for one longer than the hash lanes take: whichever
    // byte changed, and whatever part of the end is missing, hostd's startup check fails.
    int number=0;
    const auto refused=[&](const std::string& good,const std::string& onDisk){
        const std::string name="part"+std::to_string(++number)+".dll";const fs::path dir=root/"places",lm=dir/"payload-manifest.v1.json",ls=dir/"payload-manifest.v1.sig";
        put(dir/"chudware-hostd.exe","HOSTD");put(dir/name,onDisk);signedManifest(lm,ls,{{"chudware-hostd.exe","executable","HOSTD"},{name,"library",good}});
        int calls=0;return !verifyPayloadManifestPinned(dir,lm,ls,dir/"chudware-hostd.exe",[&]{++calls;}).ok&&calls==0;};
    for(const std::string& good:{std::string(2*kPayloadPieceBytes+9,'P'),big}){
        for(const std::size_t at:changedPlaces(good.size())){std::string bad=good;bad[at]='X';require(refused(good,bad),"a changed byte stops the start wherever it is");}
        for(const std::size_t kept:{good.size()-1,2*kPayloadPieceBytes,kPayloadPieceBytes,std::size_t{0}})require(refused(good,good.substr(0,kept)),"a shortened file stops the start");
    }
    require(longFile("libcef.dll",bigTampered)==std::pair<bool,int>(false,1),"libcef is checked after the callback and still fails the payload");
}
#endif
#endif
// Flushed stage markers so a hang or crash names the section it stopped in.
static void stage(const char*name){std::cerr<<"stage: "<<name<<std::endl;}
// Process-unique fixture root so concurrent or orphaned runs never share files.
int main(){const fs::path root=fs::temp_directory_path()/("chudware-security-test-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));fs::remove_all(root);fs::create_directories(root);stage("integrity");put(root/"worker/chudware-worker","worker");
#ifndef _WIN32
fs::permissions(root/"worker/chudware-worker",fs::perms::owner_read|fs::perms::owner_write,fs::perm_options::replace);
#endif
auto ok=verifyManifestEntry(root,"worker/chudware-worker",6,"87eba76e7f3164534045ba922e7770fb58bbd14ad732bbf5ba6f11cc56989e6e",
#ifndef _WIN32
0600
#else
0
#endif
);if(!ok.ok)std::cerr<<ok.detail<<" reason="<<integrityReasonName(ok.reason)<<'\n';require(ok.ok,"matching worker bytes accepted");put(root/"worker/chudware-worker","changed");require(verifyManifestEntry(root,"worker/chudware-worker",7,"87eba76e7f3164534045ba922e7770fb58bbd14ad732bbf5ba6f11cc56989e6e").reason==IntegrityReason::HashMismatch,"changed worker rejected");require(verifyManifestEntry(root,"../outside",0,std::string(64,'0')).reason==IntegrityReason::UnsafePath,"parent traversal rejected");require(verifyManifestEntry(root,"/absolute",0,std::string(64,'0')).reason==IntegrityReason::UnsafePath,"absolute path rejected");
#ifndef _WIN32
fs::create_symlink(root/"worker/chudware-worker",root/"worker/link");require(verifyManifestEntry(root,"worker/link",7,std::string(64,'0')).reason==IntegrityReason::SymlinkRejected,"symlink rejected");
#endif
stage("sha256-boundaries");// verifyManifestEntry hashes payload files up to 437 MB, so SHA-256 must be right on
// every block boundary AND across the 64 KiB read chunk, not just for short strings.
// The digests come from an independent implementation (coreutils sha256sum / hashlib);
// on x86-64 these also exercise the SHA-NI path, which must agree with the scalar one.
struct ShaVector{std::size_t size;const char*digest;};
static const ShaVector kShaVectors[]={{0,"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},{1,"084fed08b978af4d7d196a7446a86b58009e636b611db16211b65a9aadff29c5"},{55,"e7313d333c272e639f790978283f9eb392e843d0f29b7016828bb1daa4aac70b"},{56,"4324d65f3c103567f5589c710bc08f8523f929a9272e3af36fc968e52abc6c27"},{57,"35df609437dcfea3279283ab79fd554e2bf78f8f7ae2de532d8ee300b09e8f73"},{63,"81c80242132f230c3bd41b3e63bbcff16107339549214a99614ff26664625055"},{64,"39e3d7b6b5d075d37d053ad89b24b41bef4f3c29760c84447cab3f3be1882241"},{65,"aacca6ff74fdbb296d165a45cecfa04e5127bc008770fbbdd48006f2d2fae95e"},{119,"9ce7368e4daf32341631b492e80359dc9f594b48453cd0dd5bf0b19279cc177e"},{128,"d2742f1f4ac6bb7ca2b239ee18402ba8b3f9f8e652d2a72973c2b9ba11c08cf6"},{129,"307f8fc2c1622b92762e818d39a185d4d667ad49a4b07ceae1f4afa008a93ec4"},{1023,"0978ee87031e207b01d2b755b5bd45956d991339b7455cd99251c30d2938840d"},{1024,"e9183d9a79aad8a047b8e67981210d50b01fc75b1edba5bc32ba3d3ec4d5056d"},{65535,"feaacf5dfeada48ff99357abd0998dd8b350c8b0603a81f573cf3ea577885f99"},{65536,"510b126e1d4ced49107fe4ab03ee54cb1c8e4caf6064e1dd29c48d4a3e74c38b"},{65537,"ad8b370d36508e55e3c9cd44667a6e36e35955d0ff9f8fe59805bb18c2db5dd8"},{65599,"5f8e1c35e118a967b1173d0c0403f861ee2abbc16b751dc54713efb2fbf728c5"},{200000,"ec0ebf98b6f2954bf0f7b839402b1ba245996c39d18e155414e91a2b4353c157"}};
for(const auto&v:kShaVectors){std::string bytes(v.size,'\0');for(std::size_t i=0;i<v.size;++i)bytes[i]=static_cast<char>((i*7+3)&0xFF);const fs::path p=root/"sha"/("v"+std::to_string(v.size)+".bin");put(p,bytes);const auto verdict=verifyManifestEntry(root,("sha/v"+std::to_string(v.size)+".bin"),v.size,v.digest);if(!verdict.ok)std::cerr<<"size="<<v.size<<" reason="<<integrityReasonName(verdict.reason)<<'\n';require(verdict.ok,"sha256 boundary vector");// One flipped bit anywhere must still fail: a fast path that skips blocks would pass above.
if(v.size){std::string flipped=bytes;flipped[v.size/2]=static_cast<char>(flipped[v.size/2]^0x01);put(p,flipped);require(verifyManifestEntry(root,("sha/v"+std::to_string(v.size)+".bin"),v.size,v.digest).reason==IntegrityReason::HashMismatch,"sha256 detects a single flipped bit");}}
stage("sha256-backends");// Windows hashes payload files through CNG; the built-in software compressor is
// its fallback and every other platform's hasher. Both must match the published
// vectors, and each other byte for byte, at block, padding and 64 KiB chunk edges.
struct TextVector{const char*text;const char*digest;};
static const TextVector kFips[]={{"","e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},{"abc","ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},{"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq","248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"}};
for(const auto&v:kFips){require(payloadSha256Hex(v.text,true)==v.digest,"software sha256 FIPS 180-2 vector");
#if defined(_WIN32)
require(payloadSha256Hex(v.text,false)==v.digest,"CNG sha256 FIPS 180-2 vector");
#endif
}
{std::string million(1000000,'a');require(payloadSha256Hex(million,true)=="cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0","software sha256 million-a vector");
#if defined(_WIN32)
require(payloadSha256Hex(million,false)=="cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0","CNG sha256 million-a vector");
#endif
}
for(const auto&v:kShaVectors){std::string bytes(v.size,'\0');for(std::size_t i=0;i<v.size;++i)bytes[i]=static_cast<char>((i*7+3)&0xFF);require(payloadSha256Hex(bytes,true)==v.digest,"software sha256 boundary vector");require(payloadSha256Hex(bytes,false)==v.digest,"payload hasher boundary vector");}
{std::uint32_t x=0x9E3779B9u;static const std::size_t kSizes[]={0,1,55,56,63,64,65,127,128,129,65535,65536,65537,131072,131073,3*1024*1024+17};
for(std::size_t size:kSizes){std::string bytes(size,'\0');for(auto&c:bytes){x^=x<<13;x^=x>>17;x^=x<<5;c=static_cast<char>(x);}
const std::string soft=payloadSha256Hex(bytes,true),platform=payloadSha256Hex(bytes,false);if(soft!=platform)std::cerr<<"size="<<size<<" software="<<soft<<" platform="<<platform<<'\n';require(soft.size()==64&&soft==platform,"payload hasher matches the software sha256");
// And through the real file path (64 KiB ReadFile/read chunks), against the software digest.
const std::string rel="sha/r"+std::to_string(size)+".bin";put(root/rel,bytes);require(verifyManifestEntry(root,rel,size,soft).ok,"file hash matches the software sha256");}}
require(verifyPayloadManifestBytes(root,"{\"product\":\"Chudware\"}\n","AAAA",VerifyMode::ManifestOnly).reason==IntegrityReason::NonCanonicalManifest,"ManifestOnly still authenticates the manifest");require(verifyPayloadManifestBytes(root,"{}","AAAA",VerifyMode::ManifestOnly).reason==IntegrityReason::InvalidSchema,"ManifestOnly still enforces the manifest schema");
require(chudware::security::release::findKey("release-v1")!=nullptr,"release key lookup");require(chudware::security::release::findKey("unknown")==nullptr,"unknown key rejected");
#if defined(__linux__)
require(installedPayloadRoot("/tmp/AppDir/usr/bin/chudware")==fs::path("/tmp/AppDir"),"linux AppDir root");
#else
require(installedPayloadRoot(root/"chudware")==root,"executable parent root");
#endif
put(root/"manifest.json","{\"product\":\"Chudware\"}\n");put(root/"manifest.sig","AAAA\n");require(verifyPayloadManifest(root,root/"manifest.json",root/"manifest.sig",VerifyMode::Full).reason==IntegrityReason::NonCanonicalManifest,"noncanonical manifest rejected");
#if defined(CHUDWARE_DEVELOPER_BUILD)
stage("manifest-layouts");manifestLayouts(root/"layouts");
stage("many-files");manyFiles(root/"many-files");
#endif
#if defined(_WIN32) && defined(CHUDWARE_DEVELOPER_BUILD)
stage("pinned-payload");pinnedPayload(root/"pinned");
#endif
// Pinned files stay open (shared for delete) until exit, so cleanup is best effort.
std::error_code cleanup;fs::remove_all(root,cleanup);std::cout<<"security tests passed\n";}
