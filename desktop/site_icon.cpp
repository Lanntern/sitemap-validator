#include "site_icon.hpp"
#include "archive.hpp"
#include <winrt/base.h>
#include <windows.h>
#include <wincodec.h>
#include <chrono>
#include <fstream>

namespace desktop {
namespace {
namespace fs=std::filesystem;
constexpr size_t limit=256*1024;

struct Candidate {
    IconPixels pixels;
    unsigned score=0;
};
constexpr unsigned preferred_score=icon_pixels*4+icon_pixels;

Candidate decode(string& bytes,IWICImagingFactory& factory) {
    if (bytes.empty() || bytes.size()>limit) return {};
    winrt::com_ptr<IWICStream> stream;
    winrt::com_ptr<IWICBitmapDecoder> decoder;
    if (FAILED(factory.CreateStream(stream.put())) ||
        FAILED(stream->InitializeFromMemory(reinterpret_cast<BYTE*>(bytes.data()),static_cast<DWORD>(bytes.size()))) ||
        FAILED(factory.CreateDecoderFromStream(stream.get(),nullptr,WICDecodeMetadataCacheOnDemand,decoder.put()))) return {};
    GUID format{};
    if (FAILED(decoder->GetContainerFormat(&format)) ||
        (format!=GUID_ContainerFormatIco && format!=GUID_ContainerFormatPng &&
         format!=GUID_ContainerFormatJpeg && format!=GUID_ContainerFormatGif && format!=GUID_ContainerFormatBmp)) return {};
    UINT count=0,width=0,height=0;
    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrameCount(&count)) || count<1 || count>64) return {};
    unsigned score=0;
    for (UINT index=0;index<count;++index) {
        winrt::com_ptr<IWICBitmapFrameDecode> candidate;
        UINT x=0,y=0;
        if (FAILED(decoder->GetFrame(index,candidate.put())) || FAILED(candidate->GetSize(&x,&y)) ||
            !x || !y || x>2048 || y>2048) continue;
        const auto size=std::min({x,y,icon_pixels});
        const auto quality=size*4+size*std::min(x,y)/std::max(x,y);
        if (quality<=score) continue;
        score=quality;
        frame=std::move(candidate);
        width=x;
        height=y;
    }
    if (!frame) return {};
    const auto longest=std::max(width,height);
    width=std::max(1u,width*icon_pixels/longest);
    height=std::max(1u,height*icon_pixels/longest);
    winrt::com_ptr<IWICBitmapScaler> scaler;
    winrt::com_ptr<IWICFormatConverter> converter;
    if (FAILED(factory.CreateBitmapScaler(scaler.put())) ||
        FAILED(scaler->Initialize(frame.get(),width,height,WICBitmapInterpolationModeHighQualityCubic)) ||
        FAILED(factory.CreateFormatConverter(converter.put())) ||
        FAILED(converter->Initialize(scaler.get(),GUID_WICPixelFormat32bppPBGRA,WICBitmapDitherTypeNone,
                                     nullptr,0,WICBitmapPaletteTypeCustom))) return {};
    IconPixels bitmap(width*height*4),pixels(icon_pixels*icon_pixels*4);
    if (FAILED(converter->CopyPixels(nullptr,width*4,static_cast<UINT>(bitmap.size()),bitmap.data()))) return {};
    for (unsigned row=0;row<height;++row) {
        const auto offset=((row+(icon_pixels-height)/2)*icon_pixels+(icon_pixels-width)/2)*4;
        std::copy_n(bitmap.data()+row*width*4,width*4,pixels.data()+offset);
    }
    return {std::move(pixels),score};
}

void cache_icon(const fs::path& file,const string& bytes) {
    fs::create_directories(file.parent_path());
    const auto temp=fs::path(file.wstring()+L"."+std::to_wstring(GetCurrentProcessId())+L".tmp");
    {
        std::ofstream out(temp,std::ios::binary);
        if (!out.write(bytes.data(),static_cast<std::streamsize>(bytes.size()))) return;
    }
    if (!MoveFileExW(temp.c_str(),file.c_str(),MOVEFILE_REPLACE_EXISTING)) {
        std::error_code ec;
        fs::remove(temp,ec);
    }
}
}

IconPixels site_icon(const string& origin,const fs::path& cache,bool refresh,std::stop_token cancel) {
    if (FAILED(CoInitializeEx(nullptr,COINIT_MULTITHREADED))) return {};
    struct Apartment { ~Apartment() { CoUninitialize(); } } apartment;
    winrt::com_ptr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory,nullptr,CLSCTX_INPROC_SERVER,
                                __uuidof(IWICImagingFactory),factory.put_void()))) return {};
    const auto file=cache/("ranked-"+archive::digest(origin)+".icon");
    IconPixels cached;
    try {
        auto body=archive::bytes(file,limit);
        cached=decode(body,*factory.get()).pixels;
        if (!cached.empty() && fs::file_time_type::clock::now()-fs::last_write_time(file)<std::chrono::days(7))
            return cached;
    } catch (const std::exception&) {}
    if (cached.empty()) {
        try {
            auto previous=archive::bytes(cache/(archive::digest(origin)+".icon"),limit);
            cached=decode(previous,*factory.get()).pixels;
        } catch (const std::exception&) {}
    }
    if (!refresh || cancel.stop_requested()) return cached;
    auto site=parse_url(origin+"/");
    if (!site || site->origin!=origin) return cached;
    std::set<string> origins{origin};
    auto page=fetch(*site,origins,3,64*1024);
    std::vector<string> targets;
    if (page.status==200 && page.error.empty() && html_response(page)) {
        const auto head=document_setup_head(page);
        for (const auto& link:head["links"]) {
            const auto role=link["role"].asString();
            if (role!="icon" && !role.starts_with("apple-touch-icon")) continue;
            const auto url=parse_url(link["href"].asString(),head["base_url"].asString());
            if (!url || url->origin!=origin || url->fragment ||
                std::ranges::find(targets,url->absolute)!=targets.end()) continue;
            targets.push_back(url->absolute);
            if (targets.size()==6) break;
        }
    }
    targets.push_back(origin+"/favicon.ico");
    Candidate best;
    string bestBody;
    for (const auto& target:targets) {
        if (cancel.stop_requested()) break;
        const auto url=parse_url(target);
        if (!url) continue;
        auto response=fetch(*url,origins,3,limit);
        if (response.status!=200 || !response.error.empty() || response.truncated) continue;
        auto candidate=decode(response.body,*factory.get());
        if (candidate.score<=best.score) continue;
        best=std::move(candidate);
        bestBody=std::move(response.body);
        if (best.score==preferred_score) break;
    }
    if (best.pixels.empty()) return cached;
    try { cache_icon(file,bestBody); } catch (const std::exception&) {}
    return std::move(best.pixels);
}
}
