#pragma once
#include <string>

// Changes the display name in Epic account responses, but only for the player's own account.
enum class NameResult {
    NoProfile,    // Not a single-account response; pass it on unchanged.
    SomeoneElse,  // A friend's or another player's account; pass it on unchanged.
    AlreadySet,
    Changed
};

// The account that logged in, from Epic's login and token-check responses. Empty for anything else.
// Only the account id is read; tokens are never looked at or kept.
std::string account_from_login(const std::string& target, const std::string& body);

// own_account may be empty when no login has been seen yet; a single lookup then counts as the
// player's own, because that is what the game asks for first.
NameResult rewrite_profile(std::string& body, const std::string& target, const std::string& desired,
                           const std::string& own_account);
