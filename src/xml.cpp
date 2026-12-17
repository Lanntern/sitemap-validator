#include "audit.hpp"

#include <expat.h>

#include <memory>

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
        auto& names = state.document.qualified_names;
        auto found = names.lower_bound(std::string_view(name));
        if (found == names.end() || *found != name) found = names.emplace_hint(found, name);
        const std::string_view qualified(*found);
        const auto separator = qualified.find('\x1f');
        element.name = qualified.substr(separator == qualified.npos ? 0 : separator + 1);
        if (separator != qualified.npos) element.ns = qualified.substr(0, separator);
        element.line = line_number(state.parser);
        for (; *attrs; attrs += 2) element.attrs.emplace_back(attrs[0], attrs[1]);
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
    if (!parser) {
        Xml result;
        result.error = "Cannot initialize XML parser";
        return result;
    }
    Parser state{parser.get(), {}, {}};
    XML_SetUserData(parser.get(), &state);
    XML_SetElementHandler(parser.get(), start, finish);
    XML_SetCharacterDataHandler(parser.get(), characters);
    XML_SetStartDoctypeDeclHandler(parser.get(), [](void* data, const XML_Char*, const XML_Char*,
                                                     const XML_Char*, int) {
        static_cast<Parser*>(data)->stop("DOCTYPE is forbidden in sitemap input");
    });
    XML_SetXmlDeclHandler(parser.get(), [](void* data, const XML_Char*, const XML_Char* encoding, int) {
        constexpr std::string_view utf8 = "utf-8";
        const std::string_view specified(encoding ? encoding : "");
        bool matches = specified.size() == utf8.size();
        for (size_t i = 0; matches && i < utf8.size(); ++i) {
            char ch = specified[i];
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            matches = ch == utf8[i];
        }
        if (encoding && !matches) {
            static_cast<Parser*>(data)->stop("Sitemaps must declare UTF-8 encoding");
        }
    });
    XML_SetProcessingInstructionHandler(parser.get(), [](void* data, const XML_Char* target, const XML_Char* content) {
        auto& self = *static_cast<Parser*>(data);
        if (std::string_view(target) != "xml-stylesheet") return;
        self.document.stylesheet = true;
        try {
            std::string_view text(content);
            auto key = text.find("href");
            if (key == text.npos) return;
            auto rest = trim(text.substr(key + 4));
            if (!rest.starts_with('=')) return;
            rest = trim(std::string_view(rest).substr(1));
            if (rest.size() < 2 || (rest.front() != '\'' && rest.front() != '"')) return;
            auto end = rest.find(rest.front(), 1);
            if (end != rest.npos) self.document.stylesheet_href = rest.substr(1, end - 1);
        } catch (...) {
            self.stop("Cannot inspect XML processing instruction");
        }
    });
    if (XML_Parse(parser.get(), body.data(), static_cast<int>(body.size()), XML_TRUE) != XML_STATUS_OK) {
        state.document.error = state.stop_reason ? state.stop_reason : XML_ErrorString(XML_GetErrorCode(parser.get()));
        state.document.error_line = line_number(parser.get());
#if XML_MAJOR_VERSION > 2 || (XML_MAJOR_VERSION == 2 && XML_MINOR_VERSION >= 9)
        state.document.error_column = static_cast<unsigned>(XML_GetCurrentColumnNumber64(parser.get())) + 1;
        auto offset = XML_GetCurrentByteIndex64(parser.get());
#else
        state.document.error_column = static_cast<unsigned>(XML_GetCurrentColumnNumber(parser.get())) + 1;
        auto offset = XML_GetCurrentByteIndex(parser.get());
#endif
        if (offset >= 0) {
            state.document.error_offset = static_cast<size_t>(offset);
            const auto start = state.document.error_offset > 48 ? state.document.error_offset - 48 : 0;
            state.document.error_excerpt = body.substr(start, 144);
            for (auto& ch : state.document.error_excerpt)
                if (static_cast<unsigned char>(ch) > 126 || (ch < 32 && ch != '\n' && ch != '\t')) ch = '?';
        }
    }
    return std::move(state.document);
}
