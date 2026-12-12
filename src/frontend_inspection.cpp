#include <algorithm>

#include "audit.hpp"

void audit_frontend(const Url& page, Value& evidence, Report& report) {
    const auto& counts = evidence["counts"];
    const auto& scales = evidence["scales"];
    const auto& dom = evidence["dom"];
    const auto emit = [&](const char* level, const char* rule, const char* title, const char* fix, const Value& data) {
        report.add(level, rule, page.absolute, title, {}, 0, fix, data);
    };
    auto& style = evidence["visual_style"];
    style["label"] = "Consistency and maintainability";
    style["coverage"] = "Visible light-DOM text and inspected first-party stylesheets";
    const auto& typography = evidence["typography"];
    if (counts["sheets"].asUInt() > 0 && typography["sampled"].asUInt() >= 3 &&
        !counts["capped"].asBool() && !dom["capped"].asBool()) {
        const auto add = [&](const char* name, unsigned maximum, unsigned discount, const char* measured) {
            Value criterion;
            criterion["label"] = name;
            criterion["maximum"] = maximum;
            criterion["points"] = maximum - std::min(maximum, discount);
            criterion["measured"] = measured;
            style["criteria"].append(criterion);
            style["score"] = style["score"].asUInt() + criterion["points"].asUInt();
        };
        const auto over = [](unsigned value, unsigned limit) { return value > limit ? value - limit : 0; };
        add("Typography scale", 40,
            4 * over(scales["font-size"]["distinct"].asUInt(), 9) +
            3 * over(typography["distinct_sizes"].asUInt(), 9) +
            2 * over(scales["font-weight"]["distinct"].asUInt(), 6),
            "Literal and rendered font sizes plus literal font weights.");
        add("Reusable visual tokens", 35,
            2 * over(scales["color"]["distinct"].asUInt(), 16) +
            2 * over(scales["background-color"]["distinct"].asUInt(), 16) +
            3 * over(scales["border-radius"]["distinct"].asUInt(), 8) +
            3 * over(scales["gap"]["distinct"].asUInt(), 8),
            "Literal palette, radius and gap sizes.");
        add("Stylesheet maintenance", 25, 4 * evidence["duplicate"].size() +
            over(counts["important"].asUInt(), 12) + evidence["long_selectors"].size(),
            "Consecutive duplicate rules, very long selectors and important declarations.");
    } else {
        style["reason"] = "A complete sample of first-party CSS and at least three visible text elements is required.";
    }
    if (!evidence["duplicate"].empty())
        emit("warning", "css.adjacent_duplicate_rule", "Adjacent CSS rules repeat the same selector and declarations.",
             "Keep one copy in the same cascade context. Inspect the supplying stylesheet.", evidence["duplicate"]);
    if (!evidence["long_selectors"].empty())
        emit("info", "css.long_selector", "Some selectors are longer than the strict maintenance budget.",
             "Prefer a named component class where it expresses the same intent.", evidence["long_selectors"]);
    if (counts["important"].asUInt() > 25) {
        Value row;
        row["important_declarations"] = counts["important"];
        row["checked_declarations"] = counts["declarations"];
        emit("warning", "css.important_budget", "The inspected CSS exceeds 25 important declarations.",
             "Check cascade layer order and selector specificity before adding overrides. Keep deliberate accessibility overrides.", row);
    }
    const auto scale = [&](const char* property, unsigned budget) {
        auto row = scales[property];
        if (row["distinct"].asUInt() <= budget) return;
        row["property"] = property;
        row["budget"] = budget;
        report.add("warning", "css.design_token_scale", page.absolute,
                   "The literal " + string(property) + " scale exceeds the strict size budget.", {}, 0,
                   "Group genuinely equivalent values into a small named token scale. Keep responsive and semantic variations that serve distinct needs.", row);
    };
    scale("font-size", 9);
    scale("font-weight", 6);
    scale("line-height", 8);
    scale("color", 16);
    scale("background-color", 16);
    scale("border-radius", 8);
    scale("gap", 8);
    scale("padding", 12);
    scale("margin", 12);
    if (!dom["repeated_ids"].empty())
        emit("warning", "dom.duplicate_id", "Elements repeat an ID in the inspected document.",
             "Give each element a unique ID and update matching fragment links and ARIA references.", dom["repeated_ids"]);
    if (dom["observed_elements"].asUInt() > 1500 || dom["maximum_depth"].asUInt() > 32 || dom["widest_element"].asUInt() > 60)
        emit("warning", "dom.complexity_budget", "The page exceeds at least one strict DOM complexity budget.",
             "Inspect repeated elements, deeply nested wrappers and large hidden lists.", dom);
    if (counts["capped"].asBool() || dom["capped"].asBool())
        emit("info", "css.observation_limit", "The browser reached a CSS or DOM inspection limit.",
             "Inspect large stylesheets separately for full coverage.", counts);
}
