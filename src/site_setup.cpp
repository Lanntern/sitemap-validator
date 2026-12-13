#include "audit.hpp"

#include <algorithm>
#include <memory>

namespace {
string member(const Value& row, const char* key) {
    return row.isObject() && row[key].isString() ? row[key].asString() : string();
}

std::pair<unsigned, unsigned> dimensions(std::string_view input, size_t offset, unsigned size, bool little_endian = false) {
    if (offset > input.size() || size * 2 > input.size() - offset) return {};
    auto side = [&](size_t at) {
        unsigned value = 0;
        for (unsigned i = 0; i < size; ++i)
            value = (value << 8) | static_cast<unsigned char>(input[at + (little_endian ? size - i - 1 : i)]);
        return value;
    };
    return {side(offset), side(offset + size)};
}

struct Image {
    string format;
    std::vector<std::pair<unsigned, unsigned>> sizes;
};

Image inspect_image(std::string_view bytes) {
    if (bytes.size() >= 24 && bytes.starts_with("\x89PNG\r\n\x1a\n") && bytes.substr(12, 4) == "IHDR")
        return {"PNG", {dimensions(bytes, 16, 4)}};
    if (bytes.starts_with(std::string_view("\x00\x00\x01\x00", 4)) && bytes.size() >= 6) {
        Image ico{"ICO", {}};
        unsigned count = static_cast<unsigned char>(bytes[4]) + 256u * static_cast<unsigned char>(bytes[5]);
        for (unsigned i = 0; i < count && i < 128 && 6 + 16 * (i + 1) <= bytes.size(); ++i) {
            auto [w, h] = dimensions(bytes, 6 + i * 16, 1);
            ico.sizes.emplace_back(w ? w : 256, h ? h : 256);
        }
        if (!ico.sizes.empty()) return ico;
    }
    if (bytes.starts_with("GIF87a") || bytes.starts_with("GIF89a")) return {"GIF", {dimensions(bytes, 6, 2, true)}};
    if (bytes.starts_with("\xff\xd8\xff")) {
        Image jpeg{"JPEG", {}};
        for (size_t i = 2; i + 8 < bytes.size() && static_cast<unsigned char>(bytes[i]) == 255;) {
            const unsigned marker = static_cast<unsigned char>(bytes[i + 1]);
            if (marker == 0xC0 || marker == 0xC1 || marker == 0xC2 || marker == 0xC3) {
                auto [h, w] = dimensions(bytes, i + 5, 2);
                jpeg.sizes.emplace_back(w, h);
                break;
            }
            const auto length = 256 * static_cast<unsigned char>(bytes[i + 2]) + static_cast<unsigned char>(bytes[i + 3]);
            if (length < 2) break;
            i += static_cast<size_t>(length) + 2;
        }
        return jpeg;
    }
    if (bytes.size() >= 16 && bytes.starts_with("RIFF") && bytes.substr(8, 4) == "WEBP") {
        if (bytes.size() >= 30 && bytes.substr(12, 4) == "VP8X") {
            const auto [w, h] = dimensions(bytes, 24, 3, true);
            return {"WebP", {{w + 1, h + 1}}};
        }
        if (bytes.size() >= 30 && bytes.substr(12, 4) == "VP8 ") {
            const auto [w, h] = dimensions(bytes, 26, 2, true);
            return {"WebP", {{w & 0x3fff, h & 0x3fff}}};
        }
        return {"WebP", {}};
    }
    if (bytes.size() > 12 && bytes.substr(4, 4) == "ftyp" &&
        (bytes.substr(8, 4) == "avif" || bytes.substr(8, 4) == "avis")) return {"AVIF", {}};
    if (const auto offset = bytes.find("<svg"); offset != bytes.npos && offset < 1024) {
        auto xml = parse_xml(string(bytes));
        if (xml.error.empty() && !xml.elements.empty() && xml.elements[0].name == "svg")
            return {"SVG", {}};
    }
    return {};
}

string base64(std::string_view input) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    string output;
    output.reserve((input.size() + 2) / 3 * 4);
    for (size_t i = 0; i < input.size(); i += 3) {
        const auto x = static_cast<unsigned char>(input[i]);
        const auto y = i + 1 < input.size() ? static_cast<unsigned char>(input[i + 1]) : 0;
        const auto z = i + 2 < input.size() ? static_cast<unsigned char>(input[i + 2]) : 0;
        output += alphabet[x >> 2];
        output += alphabet[(x & 3) << 4 | y >> 4];
        output += i + 1 < input.size() ? alphabet[(y & 15) << 2 | z >> 6] : '=';
        output += i + 2 < input.size() ? alphabet[z & 63] : '=';
    }
    return output;
}

struct Candidate {
    string role, raw, base;
    Value attributes;
    bool optional = false;
};

bool media_type_matches(string type, const string& format) {
    type = lower(trim(std::string_view(type).substr(0, type.find(';'))));
    if (type.empty() || type == "application/octet-stream") return true;
    if (format == "ICO") return type == "image/x-icon" || type == "image/vnd.microsoft.icon";
    if (format == "SVG") return type == "image/svg+xml";
    return type == "image/" + lower(format);
}
}

void audit_site_setup(const Options& options, const Url& url, const std::set<string>& origins,
                      const Response* existing, Report& report) {
    auto& setup = report.diagnostics["site_setup"];
    setup["page"] = url.absolute;
    setup["assets"] = Value(Json::arrayValue);
    auto downloaded = existing ? Response{} : fetch(url, origins, std::min(options.timeout, 10u), 96 * 1024);
    const auto& document = existing ? *existing : downloaded;
    const auto final = parse_url(document.final_url);
    if (!final || !document.error.empty() || document.status < 200 || document.status >= 300 || !html_response(document)) {
        setup["status"] = "document unavailable";
        return;
    }
    setup["page"] = final->absolute;
    const auto head = document_setup_head(document);
    const auto base = member(head, "base_url");
    setup["status"] = head["head_complete"].asBool() ? "inspected" : "partial head";
    const auto& meta = head["metadata"];
    const auto emit = [&](const char* level, const char* code, const char* title, const char* fix, const Value& evidence = {}) {
        report.add(level, code, final->absolute, title, {}, 0, fix, evidence);
    };
    std::vector<Candidate> assets;
    std::vector<string> manifests;
    bool icon = false, touch = false;
    for (const auto& link : head["links"]) {
        const auto role = member(link, "role");
        if (role == "manifest") manifests.push_back(member(link, "href"));
        else {
            icon = icon || role == "icon";
            touch = touch || role.starts_with("apple-touch-icon");
            assets.push_back({role, member(link, "href"), base, link});
        }
    }
    // A conventional root icon is useful to see even alongside declared PNG and SVG variants.
    assets.push_back({"favicon fallback", "/favicon.ico", final->origin + "/", {}, true});
    if (!touch) assets.push_back({"Apple touch fallback", "/apple-touch-icon.png", final->origin + "/", {}, true});
    const auto social = member(meta, "og:image").empty() ? member(meta, "twitter:image") : member(meta, "og:image");
    setup["social_preview"]["title_declared"] = !member(meta, "og:title").empty() || !member(meta, "twitter:title").empty();
    setup["social_preview"]["description_declared"] = !member(meta, "og:description").empty() || !member(meta, "twitter:description").empty();
    for (const string property:{"title","description"}) {
        const auto text=member(meta,("og:"+property).c_str());
        const auto chosen=text.empty()?member(meta,("twitter:"+property).c_str()):text;
        if (!chosen.empty() && chosen.size()<=1024) setup["social_preview"][property]=chosen;
    }
    setup["social_preview"]["image_declared"] = !social.empty();
    setup["viewport_declared"] = !member(meta, "viewport").empty();
    setup["description_declared"] = !member(meta, "description").empty();
    if (!social.empty()) assets.push_back({"Social preview", social, base, {}});
    else if (head["head_complete"].asBool()) setup["enhancements"].append("Add a sharing image for richer link previews.");

    if (head["head_complete"].asBool() && !social.empty()) {
        const bool og=!member(meta,"og:image").empty();
        if (member(meta,og?"og:image:alt":"twitter:image:alt").empty())
            setup["enhancements"].append(og?"Describe the sharing image in og:image:alt.":"Describe the sharing image in twitter:image:alt.");
        if (og && (member(meta,"og:image:width").empty() || member(meta,"og:image:height").empty()))
            setup["enhancements"].append("Declare the preview’s pixel dimensions in og:image:width and og:image:height.");
        if (!setup["social_preview"]["description_declared"].asBool())
            setup["enhancements"].append("Add og:description to control the text shown with the sharing image.");
    }
    auto& app = setup["manifest"];
    app["status"] = manifests.empty() ? "not declared" : "declared";
    if (manifests.size() > 1)
        emit("warning", "setup.multiple_manifests", "The page declares more than one app manifest.",
             "Keep a single manifest link for the web app.");
    if (!manifests.empty()) {
        const auto target = parse_url(manifests.front(), base);
        if (!target || target->fragment) {
            emit("warning", "setup.invalid_manifest_url", "The app manifest reference is not a usable URL.",
                 "Set the manifest link to the address of the JSON manifest.");
        } else {
            app["url"] = target->absolute;
            if (!origins.contains(target->origin)) {
                app["status"] = "outside configured scope";
            } else {
                const auto response = fetch(*target, origins, std::min(options.timeout, 10u), 128 * 1024);
                Json::CharReaderBuilder builder;
                builder["collectComments"] = false;
                builder["failIfExtra"] = true;
                builder["stackLimit"] = 64;
                std::unique_ptr<Json::CharReader> parser(builder.newCharReader());
                string errors;
                Value manifest;
                const auto& body = response.body;
                if (!response.error.empty() || response.status != 200 || response.truncated ||
                    !parser->parse(body.data(), body.data() + body.size(), &manifest, &errors) || !manifest.isObject()) {
                    app["status"] = "invalid or unavailable";
                    emit("warning", "setup.manifest_unreadable", "The app manifest could not be read as a complete JSON object.",
                         "Check its status and Content-Type. Configure the route to serve the manifest instead of an HTML fallback.", app);
                } else {
                    app["status"] = "parsed";
                    const auto manifest_base = response.final_url;
                    for (const auto* key : {"name", "short_name", "description", "display", "id", "theme_color", "background_color"})
                        if (!member(manifest, key).empty()) app[key] = member(manifest, key).substr(0, 240);
                    if (member(app, "name").empty() && member(app, "short_name").empty())
                        emit("warning", "setup.pwa_name_missing", "The manifest supplies neither name nor short_name.",
                             "Add a user-facing name and a concise short_name for app launchers.");
                    if (member(app,"theme_color").empty() && member(meta,"theme-color").empty())
                        setup["enhancements"].append("Set theme_color to match the installed app’s toolbar to the site.");
                    if (member(app,"background_color").empty())
                        setup["enhancements"].append("Match background_color to the initial page background to reduce launch flashes.");
                    if (member(app,"short_name").empty() && member(app,"name").size()>24)
                        setup["enhancements"].append("Provide a short_name that fits beneath the app icon.");
                    if (member(app, "description").empty()) setup["enhancements"].append("Add a manifest description for the install dialog.");
                    if (member(app, "id").empty()) setup["enhancements"].append("Add an explicit stable app id before changing the launch URL.");
                    if (!manifest["screenshots"].isArray() || manifest["screenshots"].empty())
                        setup["enhancements"].append("Add narrow and wide screenshots with descriptive labels for richer install dialogs.");
                    const auto start = parse_url(member(manifest, "start_url"), manifest_base);
                    const auto scope = parse_url(member(manifest, "scope"), manifest_base);
                    if (start) app["start_url"] = start->absolute;
                    if (scope) app["scope"] = scope->absolute;
                    if (!start || start->origin != final->origin ||
                        (scope && (scope->origin != start->origin || !start->path.starts_with(scope->path))))
                        emit("warning", "setup.pwa_launch_scope", "The manifest is missing a same-origin start URL inside the app scope.",
                             "Set start_url to the app entry page and scope to the path the app should control.", app);
                    else assets.push_back({"App launch page", start->absolute, manifest_base, {}});
                    if (member(app, "display").empty() || member(app, "display") == "browser")
                        setup["enhancements"].append("Choose a standalone or minimal-ui display mode if the app should open in its own window.");
                    const auto mime = lower(response.header("content-type"));
                    if (!mime.starts_with("application/manifest+json") && !mime.starts_with("application/json"))
                        emit("warning", "setup.manifest_type", "The manifest Content-Type does not identify a manifest or JSON.",
                             "Serve application/manifest+json for the manifest file.");
                    for (const auto* key : {"icons", "screenshots"}) {
                        if (!manifest[key].isArray()) continue;
                        const auto role = string(key) == "icons" ? "PWA icon" : "PWA screenshot";
                        const auto budget = std::min<Json::ArrayIndex>(manifest[key].size(), 12);
                        for (Json::ArrayIndex i = 0; i < budget; ++i) {
                            const auto& entry = manifest[key][i];
                            Value attrs;
                            for (const auto* item : {"type", "sizes", "purpose", "form_factor", "label"})
                                if (!member(entry, item).empty()) attrs[item] = member(entry, item).substr(0, 160);
                            assets.push_back({role, member(entry, "src"), manifest_base, attrs});
                        }
                        if (manifest[key].size() > budget) setup["asset_budget_limited"] = true;
                    }
                }
            }
        }
    }

    std::vector<Url> urls;
    std::set<string> scheduled;
    for (const auto& asset : assets) {
        const auto address = parse_url(asset.raw, asset.base);
        if (address && origins.contains(address->origin) && scheduled.insert(address->absolute).second && urls.size() < 24)
            urls.push_back(*address);
    }
    const auto responses = fetch_batch(urls, origins, std::min(options.timeout, 8u), 512 * 1024, options.jobs, true, {},
        [&](size_t done) { options.step("site-setup", {}, done, urls.size()); });
    std::map<string, size_t> by_url;
    for (size_t i = 0; i < urls.size(); ++i) by_url.emplace(urls[i].absolute, i);
    // Store each preview once, even when one image serves several roles.
    size_t preview_budget = 2 * 1024 * 1024;
    std::set<string> previewed;
    bool available_icon = false, available_touch = false, maskable = false, pwa192 = false, pwa512 = false;
    for (const auto& asset : assets) {
        Value row = asset.attributes.isObject() ? asset.attributes : Value(Json::objectValue);
        row.removeMember("href");
        row["role"] = asset.role;
        const auto address = parse_url(asset.raw, asset.base);
        if (!address) {
            row["status"] = "invalid URL";
        } else {
            row["url"] = address->absolute;
            if (!origins.contains(address->origin)) row["status"] = "outside configured scope";
            else if (!by_url.contains(address->absolute)) {
                row["status"] = "budget limit";
                setup["asset_budget_limited"] = true;
            } else {
                const auto& response = responses.at(by_url.at(address->absolute));
                row["http_status"] = static_cast<int>(response.status);
                if (response.final_url != address->absolute) row["final_url"] = response.final_url;
                if (!response.error.empty() || response.status < 200 || response.status >= 300) row["status"] = "unavailable";
                else if (asset.role == "App launch page") row["status"] = html_response(response) ? "verified HTML" : "not HTML";
                else {
                    const auto image = inspect_image(response.body);
                    row["format"] = image.format;
                    row["status"] = image.format.empty() ? "unrecognized image" : "verified";
                    row["content_type"] = response.header("content-type");
                    if (!image.format.empty()) {
                        if (!media_type_matches(response.header("content-type"), image.format) ||
                            !media_type_matches(member(row, "type"), image.format)) {
                            emit("warning", "setup.image_type_mismatch", "The image bytes disagree with the declared image type.",
                                 "Correct the Content-Type or type attribute to match the encoded graphic.", row);
                        }
                        for (const auto& [width, height] : image.sizes) if (width && height)
                            row["detected_sizes"].append(std::to_string(width) + "×" + std::to_string(height));
                        const auto declared = lower(member(row, "sizes"));
                        if (!declared.empty() && !image.sizes.empty() && declared != "any") {
                            string tokens = " ";
                            for (unsigned char ch : declared) tokens += ch == '\t' || ch == '\r' || ch == '\n' ? ' ' : static_cast<char>(ch);
                            tokens += ' ';
                            bool mismatch = false;
                            for (size_t start = 1; start < tokens.size();) {
                                const auto end = tokens.find(' ', start);
                                const auto value = tokens.substr(start, end - start);
                                if (!value.empty() && value != "any" && std::ranges::none_of(image.sizes, [&](const auto& size) {
                                    return value == std::to_string(size.first) + "x" + std::to_string(size.second);
                                })) mismatch = true;
                                start = end + 1;
                            }
                            if (mismatch) emit("warning", "setup.image_size_mismatch",
                                "The declared icon or screenshot sizes disagree with the image header.",
                                "List only sizes that the resource actually supplies, or export the missing size.", row);
                        }
                        const bool raster = image.format == "PNG" || image.format == "ICO" ||
                            image.format == "JPEG" || image.format == "WebP" || image.format == "GIF";
                        if (raster && !response.truncated && response.body.size() <= preview_budget &&
                            !image.sizes.empty() && std::ranges::all_of(image.sizes, [](const auto& size) {
                                return size.first && size.second && size.first <= 4096 && size.second <= 4096 &&
                                       size.first * size.second <= 8'388'608;
                            }) && previewed.insert(address->absolute).second) {
                            row[image.format == "PNG" ? "preview_png" : "preview_base64"] = base64(response.body);
                            preview_budget -= response.body.size();
                        }
                        if (asset.role == "PWA icon") {
                            auto purpose = " " + member(row, "purpose") + " ";
                            maskable = maskable || purpose.find(" maskable ") != string::npos;
                            if (purpose == "  " || purpose.find(" any ") != string::npos) {
                                for (const auto& [width, height] : image.sizes) if (width == height) {
                                    pwa192 = pwa192 || width == 192;
                                    pwa512 = pwa512 || width == 512;
                                }
                                const auto sizes = " " + lower(member(row, "sizes")) + " ";
                                if (image.sizes.empty()) {
                                    pwa192 = pwa192 || sizes.find(" 192x192 ") != string::npos || (image.format == "SVG" && sizes.find(" any ") != string::npos);
                                    pwa512 = pwa512 || sizes.find(" 512x512 ") != string::npos || (image.format == "SVG" && sizes.find(" any ") != string::npos);
                                }
                            }
                        }
                    }
                    if ((asset.role == "favicon fallback" || (asset.role == "icon" && lower(address->path).ends_with(".ico"))) &&
                        !image.format.empty() && image.format != "ICO")
                        emit("warning", "setup.favicon_ico_format", "The favicon.ico endpoint serves a different image format.",
                             "Serve an actual ICO file at /favicon.ico, or explicitly declare the graphic at a URL with the correct extension.", row);
                    if (asset.role.starts_with("apple-touch-icon") || asset.role == "Apple touch fallback") {
                        if (!image.format.empty() && image.format != "PNG")
                            emit("warning", "setup.apple_touch_format", "The Apple touch icon is not PNG.",
                                 "Provide a square PNG. A 180×180 version is a practical default.", row);
                    }
                }
            }
        }
        const auto status = member(row, "status");
        if (!asset.optional && (status == "unavailable" || status == "unrecognized image" || status == "invalid URL" || status == "not HTML"))
            emit("warning", "setup.declared_asset_invalid", "A declared site setup asset could not be verified.",
                 "Check the referenced path, response type, and returned bytes.", row);
        if (status == "verified") {
            available_icon = available_icon || asset.role == "icon" || asset.role == "favicon fallback";
            available_touch = available_touch || ((asset.role.starts_with("apple-touch-icon") || asset.role == "Apple touch fallback") &&
                member(row, "format") == "PNG");
        }
        setup["assets"].append(std::move(row));
    }
    setup["favicon_verified"] = available_icon;
    setup["apple_touch_verified"] = available_touch;
    if (head["head_complete"].asBool() && !available_icon && !icon)
        setup["enhancements"].append("Declare a browser favicon with link rel=icon. An ICO fallback can cover older clients.");
    if (head["head_complete"].asBool() && !available_touch && !touch)
        setup["enhancements"].append("Add an explicit square PNG Apple touch icon for Home Screen shortcuts.");
    if (head["head_complete"].asBool() && !setup["asset_budget_limited"].asBool()) {
        if (available_touch && !touch)
            setup["enhancements"].append("Declare the existing /apple-touch-icon.png with rel=apple-touch-icon.");
        if (available_icon && !icon)
            setup["enhancements"].append("Link the existing /favicon.ico explicitly with rel=icon.");
    }
    if (member(app, "status") == "parsed") {
        app["icon_192"] = pwa192;
        app["icon_512"] = pwa512;
        app["maskable_icon"] = maskable;
        if ((!pwa192 || !pwa512) && !setup["asset_budget_limited"].asBool())
            emit("warning", "setup.pwa_icon_sizes", "The audit could not verify general-purpose app icons at both 192 and 512 pixels.",
                 "Ship square general-purpose icons at 192×192 and 512×512 and list each in the manifest.", app);
        if (!maskable) setup["enhancements"].append("Add a maskable app icon and check its safe area.");
    }
}
