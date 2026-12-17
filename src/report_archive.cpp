#include "report_archive.hpp"
#include <fstream>
#include <limits>
#include <memory>
#include <array>
#include <bit>
#include <zlib.h>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#elif defined(__APPLE__)
#include <CommonCrypto/CommonDigest.h>
#else
#include <openssl/sha.h>
#endif

namespace archive {
string bytes(const fs::path& file, size_t maximum) {
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    if (!in || in.tellg() < 0 || static_cast<size_t>(in.tellg()) > maximum)
        throw std::runtime_error("Missing or oversized report data");
    string data(static_cast<size_t>(in.tellg()), '\0');
    in.seekg(0);
    if (!in.read(data.data(), static_cast<std::streamsize>(data.size())))
        throw std::runtime_error("Cannot read report data");
    return data;
}
string digest(std::string_view data) {
    unsigned char hash[32];
    const auto* input=reinterpret_cast<const unsigned char*>(data.data());
#ifdef _WIN32
    static const auto algorithm=[] {
        BCRYPT_ALG_HANDLE handle=nullptr;
        if (BCryptOpenAlgorithmProvider(&handle,BCRYPT_SHA256_ALGORITHM,nullptr,0)<0)
            throw std::runtime_error("Cannot initialize SHA-256");
        return handle;
    }();
    if (data.size()>std::numeric_limits<ULONG>::max() ||
        BCryptHash(algorithm,nullptr,0,const_cast<PUCHAR>(input),static_cast<ULONG>(data.size()),hash,sizeof hash)<0)
        throw std::runtime_error("Cannot calculate report digest");
#elif defined(__APPLE__)
    if (data.size()>std::numeric_limits<CC_LONG>::max() ||
        !CC_SHA256(input,static_cast<CC_LONG>(data.size()),hash))
        throw std::runtime_error("Cannot calculate report digest");
#else
    if (!SHA256(input,data.size(),hash)) throw std::runtime_error("Cannot calculate report digest");
#endif
    constexpr auto alphabet="0123456789abcdef";
    string hex;
    hex.reserve(sizeof hash*2);
    for (auto byte:hash) { hex+=alphabet[byte>>4]; hex+=alphabet[byte&15]; }
    return hex;
}

namespace {
constexpr size_t chunk_limit=65536;
constexpr int raw_codec=0, deflate_codec=1, base64_codec=2;
constexpr std::string_view base64_alphabet="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
constexpr auto base64_digits=[] {
    std::array<unsigned char,256> result{};
    result.fill(64);
    for (size_t i=0;i<base64_alphabet.size();++i)
        result[static_cast<unsigned char>(base64_alphabet[i])]=static_cast<unsigned char>(i);
    return result;
}();
unsigned base64_digit(char c) { return base64_digits[static_cast<unsigned char>(c)]; }

string expand_base64(std::string_view input) {
    constexpr size_t header=5;
    if (input.size()<header) throw std::runtime_error("Invalid packed scan chunk");
    const auto get16=[&](size_t i) {
        return size_t(static_cast<unsigned char>(input[i])) | (size_t(static_cast<unsigned char>(input[i+1]))<<8);
    };
    const size_t prefix=get16(1), quartets=get16(3), packed=quartets*3;
    if (quartets==0 || prefix+packed>input.size()-header || input.size()-header+quartets>chunk_limit)
        throw std::runtime_error("Invalid packed scan chunk");
    string output;
    output.reserve(input.size()-header+quartets);
    output.append(input.substr(header,prefix));
    size_t i=header+prefix;
    for (const size_t end=i+packed;i<end;i+=3) {
        const auto a=static_cast<unsigned char>(input[i]), b=static_cast<unsigned char>(input[i+1]),
                   c=static_cast<unsigned char>(input[i+2]);
        output+=base64_alphabet[a>>2];
        output+=base64_alphabet[((a&3)<<4)|(b>>4)];
        output+=base64_alphabet[((b&15)<<2)|(c>>6)];
        output+=base64_alphabet[c&63];
    }
    output.append(input.substr(i));
    return output;
}

// Pack the longest base64 run into 6-bit digits without changing any JSON;
// literal prefix/suffix (including '=' padding) round-trip unchanged.
string pack_base64(std::string_view input) {
    size_t begin=0,length=0;
    for (size_t i=0;i<input.size();) {
        if (base64_digit(input[i])==64) { ++i; continue; }
        const auto run=i++;
        while (i<input.size() && base64_digit(input[i])!=64) ++i;
        if (i-run>length) { begin=run; length=i-run; }
    }
    const size_t quartets=length/4;
    if (quartets<=5) return {};
    string output;
    output.reserve(input.size()+5-quartets);
    output+=base64_codec;
    const auto put16=[&](size_t n) {
        output+=static_cast<char>(n&255);
        output+=static_cast<char>(n>>8);
    };
    put16(begin);
    put16(quartets);
    output.append(input.substr(0,begin));
    size_t i=begin;
    for (const size_t end=i+quartets*4;i<end;i+=4) {
        const auto a=base64_digit(input[i]), b=base64_digit(input[i+1]),
                   c=base64_digit(input[i+2]), d=base64_digit(input[i+3]);
        output+=static_cast<char>((a<<2)|(b>>4));
        output+=static_cast<char>((b<<4)|(c>>2));
        output+=static_cast<char>((c<<6)|d);
    }
    output.append(input.substr(i));
    return output;
}

// Chunks are named by the SHA-256 of their decoded contents, independent of codec.
string load_chunk(const fs::path& file,bool compact) {
    if (!fs::is_regular_file(fs::symlink_status(file))) throw std::runtime_error("Missing scan chunk");
    auto data=bytes(file,chunk_limit+(compact?1:0));
    if (data.empty()) throw std::runtime_error("Damaged scan chunk");
    if (!compact) return data;
    if (data.front()==raw_codec) {
        data.erase(0,1);
        return data;
    }
    if (data.front()==base64_codec) return expand_base64(data);
    if (data.front()!=deflate_codec) throw std::runtime_error("Unknown scan chunk codec");
    string decoded(chunk_limit,'\0');
    uLongf decoded_size=decoded.size();
    uLong encoded_size=static_cast<uLong>(data.size()-1);
    const auto* encoded=reinterpret_cast<const Bytef*>(data.data()+1);
    if (uncompress2(reinterpret_cast<Bytef*>(decoded.data()),&decoded_size,encoded,&encoded_size)!=Z_OK ||
        encoded_size!=data.size()-1 || decoded_size==0)
        throw std::runtime_error("Damaged compressed scan chunk");
    decoded.resize(decoded_size);
    return decoded;
}

bool base64_heavy(std::string_view input) {
    // Screenshots are already compressed, then wrapped as base64 in the report.
    // Avoid a dictionary/match search when representative spans are all base64.
    if (input.size()<1024) return false;
    uint64_t alphabet=0;
    for (size_t sample : {1,2,3}) {
        for (const auto c : input.substr(input.size()*sample/4,96)) {
            const auto digit=base64_digit(c);
            if (digit==64) return false;
            alphabet|=uint64_t{1}<<digit;
        }
    }
    return std::popcount(alphabet)>=45;
}

string encode(std::string_view input) {
    if (base64_heavy(input)) {
        auto packed=pack_base64(input);
        if (!packed.empty()) return packed;
    }
    const auto input_size=static_cast<uLong>(input.size());
    auto size=compressBound(input_size);
    string result(static_cast<size_t>(size)+1,'\0');
    if (compress2(reinterpret_cast<Bytef*>(result.data()+1),&size,
                  reinterpret_cast<const Bytef*>(input.data()),input_size,Z_BEST_SPEED)!=Z_OK)
        throw std::runtime_error("Cannot compress scan chunk");
    if (size>=input.size()) {
        result.resize(1);
        result.append(input);
    } else {
        result.front()=deflate_codec;
        result.resize(static_cast<size_t>(size)+1);
    }
    return result;
}
Value read_index(const fs::path& index) {
    if (fs::file_size(index)>(8u<<20)) throw std::runtime_error("Oversized scan index");
    return read_json(index);
}

template<typename Consume>
void restore_chunks(const fs::path& folder,const Value& manifest,Consume consume) {
    const auto& chunks=manifest["chunks"];
    const bool compact=manifest["version"]==2;
    if ((!compact && manifest["version"]!=1) || !chunks.isArray() || chunks.empty() || chunks.size()>100000)
        throw std::runtime_error("Invalid scan index");
    const bool legacy_mac=!compact && !manifest.isMember("digest") && manifest["snapshot"].isObject() && manifest["size"].isUInt64();
    const auto store=folder/(compact?"chunks-v2":legacy_mac?"Chunks":"chunks");
    const auto& expected_size=manifest["size"];
    if (compact && (!expected_size.isUInt64() || expected_size.asUInt64()>limit || expected_size.asUInt64()==0))
        throw std::runtime_error("Invalid scan size");
    const auto bound=compact?expected_size.asUInt64():limit;
    string verified;
    if (compact) verified.reserve(static_cast<size_t>(chunks.size())*64);
    size_t read=0;
    for (const auto& entry:chunks) {
        if (!entry.isString()) throw std::runtime_error("Invalid scan chunk identifier");
        const auto key=entry.asString();
        if (key.size()!=64 || key.find_first_not_of("0123456789abcdef")!=string::npos)
            throw std::runtime_error("Invalid scan chunk identifier");
        const auto part=load_chunk(store/key,compact);
        if (part.empty() || read+part.size()>bound || digest(part)!=key)
            throw std::runtime_error("Damaged scan chunk");
        read+=part.size();
        if (compact) {
            verified+=key;
            consume(part);
        } else {
            verified+=part;
        }
    }
    const auto& expected=manifest[legacy_mac?"contentDigest":"digest"];
    if (((legacy_mac || compact) && read!=expected_size.asUInt64()) ||
        ((!legacy_mac || !expected.isNull()) && (!expected.isString() || digest(verified)!=expected.asString())))
        throw std::runtime_error("Damaged scan archive");
    if (!compact) consume(std::move(verified));
}
}

string restore_bytes(const fs::path& folder) {
    const auto index=folder/"archive.json";
    if (!fs::exists(index)) return bytes(folder/"report.json",limit);
    const auto manifest=read_index(index);
    string result;
    restore_chunks(folder,manifest,[&](auto&& part) {
        if constexpr (std::is_rvalue_reference_v<decltype(part)>) result=std::move(part);
        else result+=part;
    });
    return result;
}

void restore_file(const fs::path& folder,const fs::path& temporary) {
    std::ofstream out(temporary,std::ios::binary);
    out.exceptions(std::ios::badbit|std::ios::failbit);
    const auto write=[&](std::string_view part) {
        out.write(part.data(),static_cast<std::streamsize>(part.size()));
    };
    const auto index=folder/"archive.json";
    if (fs::exists(index)) restore_chunks(folder,read_index(index),write);
    else write(bytes(folder/"report.json",limit));
    out.close();
}

Value restore(const fs::path& folder) {
    const auto data=restore_bytes(folder);
    Json::CharReaderBuilder builder;
    builder["rejectDupKeys"]=true;
    builder["failIfExtra"]=true;
    std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    Value value;
    string errors;
    if (!reader->parse(data.data(),data.data()+data.size(),&value,&errors))
        throw std::runtime_error("Invalid archived report");
    return value;
}

// Every scan owns its links. Removing an older scan never breaks its successors.
void seal(const fs::path& folder,const std::vector<fs::path>& previous,const Value& snapshot) {

    const auto source=folder/"report.json";
    const auto length=fs::file_size(source);
    if (length==0 || length>limit) throw std::runtime_error("Missing or oversized report data");
    std::ifstream input(source,std::ios::binary);
    if (!input) throw std::runtime_error("Cannot read report data");
    const auto store=folder/"chunks-v2";
    if (fs::exists(folder/"archive.json") || !fs::create_directory(store))
        throw std::runtime_error("Cannot create report archive");
    bool committed=false;
    struct Cleanup {
        const fs::path& store;
        const bool& committed;
        ~Cleanup() { if (!committed) { std::error_code ec; fs::remove_all(store,ec); } }
    } cleanup{store,committed};
    Value manifest;
    manifest["version"]=2;
    manifest["size"]=Json::UInt64(length);
    if (!snapshot.isNull()) manifest["snapshot"]=snapshot;
    string keys;
    auto write_chunk=[&](std::string_view part) {
        const auto key=digest(part);
        manifest["chunks"].append(key);
        keys+=key;
        auto dest=store/key;
        if (fs::exists(dest)) return;
        for (const auto& peer:previous) {
            std::error_code ec;
            auto old=peer/"chunks-v2"/key;
            if (!fs::is_regular_file(fs::symlink_status(old,ec))) continue;
            fs::create_hard_link(old,dest,ec);
            if (ec) continue;
            try {
                if (load_chunk(dest,true)==part) return;
            } catch (const std::runtime_error&) {
                // A damaged peer must not poison a newly sealed scan.
            }
            fs::remove(dest);
        }
        const auto encoded=encode(part);
        std::ofstream out(dest,std::ios::binary);
        out.exceptions(std::ios::badbit|std::ios::failbit);
        out.write(encoded.data(),static_cast<std::streamsize>(encoded.size()));
        out.close();
    };
    std::array<char,chunk_limit> read_buffer, chunk;
    size_t chunk_size=0;
    uint64_t rolling=0;
    for (uintmax_t remaining=length;remaining>0;) {
        const auto count=static_cast<size_t>(std::min<uintmax_t>(remaining,read_buffer.size()));
        if (!input.read(read_buffer.data(),static_cast<std::streamsize>(count)))
            throw std::runtime_error("Cannot read report data");
        for (size_t i=0;i<count;++i) {
            const auto c=read_buffer[i];
            chunk[chunk_size++]=c;
            rolling=(rolling<<1)+(static_cast<unsigned char>(c)+1ULL)*0x9e3779b97f4a7c15ULL;
            if (chunk_size<chunk_limit && (chunk_size<4096 || (rolling&8191)!=0)) continue;
            write_chunk(std::string_view(chunk.data(),chunk_size));
            chunk_size=0;
            rolling=0;
        }
        remaining-=count;
    }
    if (input.peek()!=std::char_traits<char>::eof() || input.bad())
        throw std::runtime_error("Report data changed while sealing");
    input.close(); // Windows cannot remove a report still open for reading.
    if (chunk_size) write_chunk(std::string_view(chunk.data(),chunk_size));
    // Bind chunk order with a fixed-width digest sequence; each decoded chunk is
    // also verified against its SHA-256, so no additional full-report hash pass.
    manifest["digest"]=digest(keys);
    write_json_atomic(folder/"archive.json",manifest);
    committed=true;
    std::error_code ec;
    fs::remove(source,ec);
}
}
