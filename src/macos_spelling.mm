#import <AppKit/AppKit.h>

#include "audit.hpp"

Value macos_spelling(std::string_view text, const string& language, const std::set<string>& ignored) {
    Value result;
    result["matches"] = Value(Json::arrayValue);
    @autoreleasepool {
        NSSpellChecker* checker = [NSSpellChecker sharedSpellChecker];
        NSString* document = [[NSString alloc] initWithBytes:text.data() length:text.size() encoding:NSUTF8StringEncoding];
        if (!checker || !document.length) return result;
        NSString* requested = [NSString stringWithUTF8String:language.c_str()];
        requested = [[requested stringByReplacingOccurrencesOfString:@"-" withString:@"_"] lowercaseString];
        NSString* base = [[requested componentsSeparatedByString:@"_"] firstObject];
        NSString* selected = nil;
        for (NSString* candidate in checker.availableLanguages) {
            NSString* name = candidate.lowercaseString;
            if ([name isEqualToString:requested]) { selected = candidate; break; }
            if (!selected && [base isEqualToString:[[name componentsSeparatedByString:@"_"] firstObject]]) selected = candidate;
        }
        if (!requested.length) selected = checker.language;
        if (!selected.length) return result;
        result["locale"] = selected.UTF8String;
        const NSUInteger length = std::min<NSUInteger>(document.length, 32'000);
        if (length < document.length) {
            NSRange character = [document rangeOfComposedCharacterSequenceAtIndex:length - 1];
            document = [document substringToIndex:character.location];
        }
        const NSInteger tag = [NSSpellChecker uniqueSpellDocumentTag];
        struct Close {
            NSSpellChecker* checker;
            NSInteger tag;
            ~Close() { [checker closeSpellDocumentWithTag:tag]; }
        } close{checker, tag};
        std::map<string, Value> findings;
        for (NSUInteger start = 0, checks = 0; start < document.length && checks < 250; ++checks) {
            const NSRange range = [checker checkSpellingOfString:document startingAt:start language:selected wrap:NO
                inSpellDocumentWithTag:tag wordCount:nullptr];
            if (range.location == NSNotFound || !range.length || NSMaxRange(range) <= start) break;
            start = NSMaxRange(range);
            NSString* word = [document substringWithRange:range];
            const string match = word.UTF8String;
            const string folded = word.lowercaseString.UTF8String;
            if (ignored.contains(folded) || match.size() <= 2 || match.size() > 80) continue;
            if (auto existing = findings.find(folded); existing != findings.end()) {
                auto& row = existing->second;
                row["count"] = row["count"].asUInt() + 1;
                continue;
            }
            if (findings.size() >= 40) break;
            NSArray<NSString*>* guesses = [checker guessesForWordRange:range inString:document
                language:selected inSpellDocumentWithTag:tag];
            Value row;
            row["matched"] = match;
            row["count"] = 1;
            if (guesses.firstObject) row["suggestion"] = guesses.firstObject.UTF8String;
            const auto contextStart = range.location > 20 ? range.location - 20 : 0;
            const auto contextEnd = std::min(document.length, start + 20);
            const auto context = [document rangeOfComposedCharacterSequencesForRange:NSMakeRange(contextStart, contextEnd - contextStart)];
            NSString* excerpt = [document substringWithRange:context];
            if (const char* encoded = excerpt.UTF8String) row["excerpt"] = encoded;
            findings.emplace(folded, std::move(row));
        }
        for (const auto& [word, row] : findings) result["matches"].append(row);
    }
    return result;
}
