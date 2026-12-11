#include "audit.hpp"

#include <expat.h>

#include <memory>
#include <strings.h>

namespace {
struct Parser {
    XML_Parser parser;
    Xml document;
    std::vector<size_t> stack;
    const char* stop_reason = nullptr;

    void stop(const char* reason) noexcept {
        stop_reason = reason;
        XML_StopParser(parser, XML_FALSE);
    }
};

unsigned line_number(XML_Parser parser) {
#if XML_MAJOR_VERSION > 2 || (XML_MAJOR_VERSION == 2 && XML_MINOR_VERSION >= 9)
    return static_cast<unsigned>(XML_GetCurrentLineNumber64(parser));
#else
    return static_cast<unsigned>(XML_GetCurrentLineNumber(parser));
#endif
}

void XMLCALL start(void* data, const XML_Char* name, const XML_Char** attrs) noexcept {
    auto& state = *static_cast<Parser*>(data);
    try {
        if (state.stack.size() >= 48 || state.document.elements.size() >= 750'000) {
            state.stop("XML exceeds the parser depth or element budget");
            return;
        }
        Element element;
        const std::string_view qualified(name);
        const auto separator = qualified.find('\x1f');
        element.name = qualified.substr(separator == qualified.npos ? 0 : separator + 1);
        if (separator != qualified.npos) element.ns = qualified.substr(0, separator);
        element.line = line_number(state.parser);
        for (; *attrs; attrs += 2) element.attrs.emplace(attrs[0], attrs[1]);
        auto index = state.document.elements.size();
        if (!state.stack.empty()) state.document.elements[state.stack.back()].children.push_back(index);
        state.document.elements.push_back(std::move(element));
        state.stack.push_back(index);
    } catch (...) {
        state.stop("Cannot allocate XML element");
    }
}

void XMLCALL finish(void* data, const XML_Char*) noexcept {
    static_cast<Parser*>(data)->stack.pop_back();
}

void XMLCALL characters(void* data, const XML_Char* text, int length) noexcept {
    auto& state = *static_cast<Parser*>(data);
    if (state.stack.empty()) return;
    try {
        state.document.elements[state.stack.back()].text.append(text, static_cast<size_t>(length));
    } catch (...) {
        state.stop("Cannot allocate XML text");
    }
}
}

Xml parse_xml(const string& body) {
    std::unique_ptr<std::remove_pointer_t<XML_Parser>, decltype(&XML_ParserFree)> parser(
        XML_ParserCreateNS("UTF-8", '\x1f'), XML_ParserFree);
    if (!parser) return {{}, "Cannot initialize XML parser", 0};
    Parser state{parser.get(), {}, {}};
    XML_SetUserData(parser.get(), &state);
    XML_SetElementHandler(parser.get(), start, finish);
    XML_SetCharacterDataHandler(parser.get(), characters);
    XML_SetStartDoctypeDeclHandler(parser.get(), [](void* data, const XML_Char*, const XML_Char*,
                                                     const XML_Char*, int) {
        static_cast<Parser*>(data)->stop("DOCTYPE is forbidden in sitemap input");
    });
    XML_SetXmlDeclHandler(parser.get(), [](void* data, const XML_Char*, const XML_Char* encoding, int) {
        if (encoding && strcasecmp(encoding, "utf-8") != 0) {
            static_cast<Parser*>(data)->stop("Sitemaps must declare UTF-8 encoding");
        }
    });
    XML_SetProcessingInstructionHandler(parser.get(), [](void* data, const XML_Char* target, const XML_Char*) {
        if (std::string_view(target) == "xml-stylesheet") static_cast<Parser*>(data)->document.stylesheet = true;
    });
    if (XML_Parse(parser.get(), body.data(), static_cast<int>(body.size()), XML_TRUE) != XML_STATUS_OK) {
        state.document.error = state.stop_reason ? state.stop_reason : XML_ErrorString(XML_GetErrorCode(parser.get()));
        state.document.error_line = line_number(parser.get());
    }
    return std::move(state.document);
}
