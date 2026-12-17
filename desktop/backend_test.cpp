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
    for (auto url:{"https://example.com/a","https://example.com/b"}) report.add("warning","sample",url,"same");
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
    check(profiles::preset_title(options)=="Quick scan");
    options["browser"]=true;
    check(profiles::preset_title(options)=="Browser checks");
    options["kind"]="robots";
    check(profiles::preset_title(options)=="Robots.txt");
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
