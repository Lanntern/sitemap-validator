#include "update.hpp"
#include "profiles.hpp"
#include <iostream>

static void check(bool result) {
    if (!result) throw std::runtime_error("Desktop backend invariant failed");
}
int main() {
    check(sodium_init()>=0);
    namespace fs=std::filesystem;
    auto folder=fs::temp_directory_path()/("audit-test-"+std::to_string(randombytes_random()));
    check(fs::create_directory(folder));
    Report report;
    report.target="https://example.com/";
    Value shared;
    shared["selector"]=".shared-navigation";
    for (auto url:{"https://example.com/a","https://example.com/b"}) report.add("warning","sample",url,"same",{},0,{},shared);
    ReportRetests retests;
    write_html(folder/"embedded.html",report,&retests);
    check(retests.size()==1 && retests[0].first=="sample" && retests[0].second.size()==2);
    check(archive::bytes(folder/"embedded.html",1048576).contains("data-retest='0'"));
    write_html(folder/"normal.html",report);
    check(!archive::bytes(folder/"normal.html",1048576).contains("data-retest='0'"));
    auto first=folder/"first",second=folder/"second";
    fs::create_directory(first);
    fs::create_directory(second);
    Value sample;
    sample["text"]=string(160000,'a');
    for (auto& dir:{first,second}) {
        sample["version"]=dir==first?1:2;
        write_json_atomic(dir/"report.json",sample);
        archive::seal(dir,dir==first?fs::path{}:first);
        check(archive::restore(dir)==sample);
    }
    auto key=read_json(first/"archive.json")["chunks"][0].asString();
    check(fs::equivalent(first/"chunks-v2"/key,second/"chunks-v2"/key));
    fs::remove_all(first);
    check(archive::restore(second)==sample);
    std::ofstream(second/"chunks-v2"/key)<<"corrupt";
    bool rejected=false;
    try { archive::restore(second); } catch (const std::exception&) { rejected=true; }
    check(rejected);
    fs::remove_all(folder);
    Value config;
    config["defaults"]["max_pages"]=5;
    config["profiles"]["slow"]["deep"]=true;
    config["sites"]["https://test/"]["profile"]="slow";
    config["sites"]["https://test/"]["max_pages"]=2;
    const auto args=scan_profiles::arguments(profiles::options(config,"https://test/"),true);
    check(args==std::vector<string>{"--max-pages","2","--deep"});
    check(profiles::preset_title(profiles::options(config,"https://test/"))=="Deep");
    Value options(Json::objectValue);
    check(profiles::preset_title(options)=="Quick check");
    options["browser"]=true;
    check(profiles::preset_title(options)=="Browser checks");
    options["kind"]="robots";
    check(profiles::preset_title(options)=="Robots.txt");
    using P=profiles::Preset;
    options["journeys"]=true;
    options["crux"]=true;
    options["explore_pages"]=5;
    profiles::apply_preset(options,P::quick);
    auto quick=scan_profiles::arguments(options,profiles::wants_browser(options));
    check(!profiles::wants_browser(options) && std::ranges::count(quick,"--explore-pages")==0 &&
          std::ranges::count(quick,"--crux")==0 && std::ranges::count(quick,"--journeys")==0);
    options.removeMember("explore_pages");
    check(profiles::scope_summary(options)=="Up to 100 URLs get HTTP checks. No browser checks.");
    profiles::apply_preset(options,P::full);
    check(profiles::preset_title(options)=="Full audit" &&
          profiles::scope_summary(options)=="Up to 250000 URLs get HTTP checks. Up to 3 URLs get browser checks.");
    options["max_pages"]=80;
    options["quality_pages"]=5;
    check(profiles::scope_summary(options)=="Up to 80 URLs get HTTP checks. Up to 5 URLs get browser checks.");
    profiles::apply_preset(options,P::verify);
    check(profiles::preset_title(options)=="Verify a fix");
    options["changes"]="/docs\n/learn";
    auto verify=scan_profiles::arguments(options,true);
    check(std::ranges::count(verify,"--browser-url")==2 && std::ranges::count(verify,"--changed-only")==1);
    profiles::skip_browser(options);
    verify=scan_profiles::arguments(options,false);
    check(!profiles::wants_browser(options) && std::ranges::count(verify,"--changed")==2 &&
          std::ranges::count(verify,"--browser-url")==0 && profiles::scope_summary(options).ends_with("No browser checks."));
    unsigned char pk[crypto_sign_PUBLICKEYBYTES],sk[crypto_sign_SECRETKEYBYTES];
    crypto_sign_keypair(pk,sk);
    char encoded[48];
    sodium_bin2base64(encoded,sizeof encoded,pk,sizeof pk,sodium_base64_VARIANT_ORIGINAL);
    string data="site-audit-windows-x64-v1 0.4.10\n";
    for (auto name:updates::names) data+=string(name)+" "+archive::digest(name)+"\n";
    string sig(crypto_sign_BYTES,'\0');
    crypto_sign_detached(reinterpret_cast<unsigned char*>(sig.data()),nullptr,
        reinterpret_cast<const unsigned char*>(data.data()),data.size(),sk);
    check(updates::verify(data,sig,encoded).number>updates::number("0.4.9"));
    rejected=false;
    try { updates::verify(data+" ",sig,encoded); } catch (const std::exception&) { rejected=true; }
    check(rejected);
    std::cout<<"Archive, profiles and signed update checks passed\n";
}
