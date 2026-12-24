#include "profile_rewrite.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <string_view>

namespace {
// Lower-case id, or empty if the text cannot be an Epic account id.
std::string clean_id(std::string text) {
    if (text.size() < 16 || text.size() > 64) return {};
    for (char& c : text) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) return {};
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

std::string id_in(const nlohmann::json& object) {
    for (const char* key : {"accountId", "account_id", "id"}) {
        if (object.contains(key) && object[key].is_string()) {
            if (auto id = clean_id(object[key].get<std::string>()); !id.empty()) return id;
        }
    }
    return {};
}

// The account asked for in "?accountId=...", when it is exactly one.
std::string id_in_query(const std::string& target) {
    const auto question = target.find('?');
    if (question == std::string::npos) return {};
    std::string found;
    std::string_view query = std::string_view(target).substr(question + 1);
    while (!query.empty()) {
        const auto end = query.find('&');
        const std::string_view part = query.substr(0, end);
        query = end == std::string_view::npos ? std::string_view{} : query.substr(end + 1);
        constexpr std::string_view key = "accountId=";
        if (!part.starts_with(key)) continue;
        if (!found.empty()) return {};
        found = clean_id(std::string(part.substr(key.size())));
    }
    return found;
}
}

std::string account_from_login(const std::string& target, const std::string& body) {
    const std::string path = target.substr(0, target.find('?'));
    if (path.find("/epic/oauth/") == std::string::npos && path.find("/account/api/oauth/") == std::string::npos) return {};
    if (body.find("\"account_id\"") == std::string::npos) return {};
    const auto value = nlohmann::json::parse(body, nullptr, false);
    if (!value.is_object() || !value.contains("account_id") || !value["account_id"].is_string()) return {};
    return clean_id(value["account_id"].get<std::string>());
}

NameResult rewrite_profile(std::string& body, const std::string& target, const std::string& desired,
                           const std::string& own_account) {
    // Cheap reject before a full parse: almost no responses carry the field.
    if (body.find("\"displayName\"") == std::string::npos) return NameResult::NoProfile;
    try {
        auto value = nlohmann::json::parse(body);
        // Longer arrays are batch lookups (friends, party members) and are never touched.
        nlohmann::json* profile = value.is_object() ? &value
            : value.is_array() && value.size() == 1 && value[0].is_object() ? &value[0] : nullptr;
        if (!profile || !profile->contains("displayName") || !(*profile)["displayName"].is_string()) return NameResult::NoProfile;
        std::string subject = id_in(*profile);
        if (subject.empty()) subject = id_in_query(target);
        if (!own_account.empty() && !subject.empty() && subject != own_account) return NameResult::SomeoneElse;
        if ((*profile)["displayName"].get<std::string>() == desired) return NameResult::AlreadySet;
        (*profile)["displayName"] = desired;
        body = value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        return NameResult::Changed;
    } catch (const std::exception&) {
        return NameResult::NoProfile; // Invalid or unsupported JSON passes through unchanged.
    }
}
