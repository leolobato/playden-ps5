// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Credentials and account names found by their shape in a log line, for every redaction path:
// diagnostics::RedactSecrets (lines Playden writes), web::LogsSource (served logs and the report) and
// tools/collect_logs.py (the same rules as Python regexes).
// Header-only, with no dependencies, so each of those libraries can use it without linking another.

#include <cstddef>
#include <string>
#include <string_view>

namespace playden::diagnostics {

namespace credential_patterns {

inline char Lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

// A regex word character for \b: ASCII letters, digits and '_'.
inline bool WordChar(char c) {
  const auto u = static_cast<unsigned char>(c);
  return (c >= '0' && c <= '9') || ((u | 0x20) >= 'a' && (u | 0x20) <= 'z') || c == '_';
}

// key at text[at], ignoring ASCII case.
inline bool KeyAt(std::string_view text, std::size_t at, std::string_view key) {
  if (text.size() - at < key.size()) return false;
  for (std::size_t i = 0; i < key.size(); ++i)
    if (Lower(text[at + i]) != key[i]) return false;
  return true;
}

// The characters of a signed value: an OAuth code, a CDN token, a URL-encoded secret.
inline bool SignedValueChar(char c) {
  return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '.' || c == '_' ||
         c == '~' || c == '%' || c == '+' || c == '/' || c == '=' || c == '-';
}

// The end of a key=value token value: blanks, query/field delimiters and Wine's escaped quote (`\"`).
inline bool TokenValueEnd(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v' || c == '&' || c == '"' ||
         c == '\'' || c == ',' || c == ';' || c == '#' || c == '<' || c == '>' || c == '\\';
}

inline constexpr std::string_view kRedacted = "<redacted>";

// Every account ID after key becomes <redacted>: a number other than 0, which is no account.
inline std::string RedactIdsAfter(std::string_view text, std::string_view key) {
  std::string out;
  out.reserve(text.size());
  std::size_t copied = 0;
  for (std::size_t at = text.find(key); at != std::string_view::npos; at = text.find(key, at + 1)) {
    const auto start = at + key.size();
    if (start >= text.size() || text[start] < '1' || text[start] > '9') continue;
    auto end = start;
    while (end < text.size() && text[end] >= '0' && text[end] <= '9') ++end;
    out.append(text.substr(copied, start - copied));
    out += kRedacted;
    copied = end;
  }
  out.append(text.substr(copied));
  return out;
}

// The value after key and before the last `before` of the text, or to its end when there is none (or it is empty).
// `before` holds what follows the closing quote: a name may have a quote too, and a cut-off line no closing one.
struct NameRule {
  std::string_view key;
  std::string_view before;
};

// What Social Club wrote on one line, from its log's format strings (2.4.0.240 and 2.4.0.302).
inline std::string RedactSocialClubLine(std::string_view line) {
  // The nickname, the email and the Steam name; and the player an invite names, with the message after it.
  static constexpr NameRule kNames[] = {
      {" to profile '", "' ("}, {" to profile: ", ""}, {"already signed in to '", ""},
      {"Sign in complete for profile '", "': "}, {"Sign in failed for profile '", ""}, {"Saved profile for ", ""},
      {"saving profile for ", ""}, {"UpdateAutoSignInData: ", ": "}, {"Profile found for offline mode: ", ""},
      {"offline profile sign in: ", ""}, {"autosignin profile: ", ""}, {"Launcher profile (", ") must"},
      {"email: ", ")"},
      {"Steam user: ", ""}, {" - From ", ""}, {" - To ", ""}, {"invite from: ", ""}, {"invite from '", ""},
      {"jvp to '", ""}, {"JVP to '", ""},
  };
  static constexpr std::string_view kIds[] = {
      "logged in as: ", "rockstar id '", "different profile (", "than game (", "invite from ", "to player ",
      "gamer: SC ",
  };
  std::string out(line);
  for (const auto& rule : kNames) {
    const auto at = out.find(rule.key);
    if (at == std::string::npos) continue;
    const auto start = at + rule.key.size();
    auto end = rule.before.empty() ? std::string::npos : out.rfind(rule.before);
    if (end == start) continue;  // no name
    if (end == std::string::npos || end < start) end = out.size();
    if (end > start) out.replace(start, end - start, kRedacted);
  }
  for (const auto key : kIds) out = RedactIdsAfter(out, key);
  return out;
}

}  // namespace credential_patterns

// The player's Rockstar account in a title log, each value as <redacted>:
// - the nickname, account ID and email on Social Club's own lines, which the sign-in helper copies after "sc| " and
//   "sdk| ", and the other players named there. Only on those lines: a game may write "Saved profile for" too.
// - the account ID on the helper's lines: rockstarId=, rockstarId and R* id.
// Running it twice gives what running it once does.
inline std::string RedactRockstarAccount(std::string_view text) {
  namespace cp = credential_patterns;
  static constexpr std::string_view kMarkers[] = {"sc| ", "sdk| "};
  std::string out;
  out.reserve(text.size());
  std::size_t copied = 0;
  for (std::size_t bar = text.find("| "); bar != std::string_view::npos; bar = text.find("| ", bar + 1)) {
    bool marked = false;
    for (const auto marker : kMarkers) {
      const auto name = marker.size() - 2;
      if (bar < copied + name || text.substr(bar - name, marker.size()) != marker) continue;
      marked = bar == name || !cp::WordChar(text[bar - name - 1]);
    }
    if (!marked) continue;
    const auto start = bar + 2;
    auto end = text.find_first_of("\r\n", start);
    if (end == std::string_view::npos) end = text.size();
    out.append(text.substr(copied, start - copied));
    out += cp::RedactSocialClubLine(text.substr(start, end - start));
    copied = end;
    bar = end - 1;
  }
  out.append(text.substr(copied));
  for (const std::string_view key : {"rockstarId=", "rockstarId ", "R* id ", "R* ID "})
    out = cp::RedactIdsAfter(out, key);
  return out;
}

// Each value becomes <redacted>; the key stays:
// - code=, token= and wsSecret= (any case, after a non-word character): a value of at least 16 characters of
//   [A-Za-z0-9._~%+/=-] that is not only lowercase letters, '_' and '-'. That covers a GOG sign-in code in a URL,
//   fastly's signed path (token=nva=...~dirs=...~token=...) and gcore's wsSecret, and keeps "exit code=1", "code=0"
//   and Playden's own error codes such as code=publication-control-collision and code=authorization_pending.
// - access_token=, refresh_token=, exchange_code=, auth_password= and epicuserid= (any case, any length), and the JSON
//   "access_token":"...", "refresh_token":"..." and "exchange_code":"..." (with blanks around the colon).
// - epicusername= (any case, after a non-word character): an unquoted token, a "..." quoted string, or Wine's \"...\"
//   escaped-quote string in trace lines.
// - standalone Epic JWT tokens starting with eg1~ (after a non-word character).
// - the Rockstar account (RedactRockstarAccount).
// Running it twice gives what running it once does.
inline std::string RedactCredentialPatterns(std::string_view text) {
  namespace cp = credential_patterns;
  static constexpr std::string_view kSignedKeys[] = {"code=", "token=", "wssecret="};
  static constexpr std::string_view kJsonTokenKeys[] = {"access_token", "refresh_token", "exchange_code"};
  static constexpr std::string_view kParamTokenKeys[] = {"access_token", "refresh_token", "exchange_code",
                                                         "auth_password", "epicuserid"};
  std::string out;
  out.reserve(text.size());
  std::size_t i = 0;
  while (i < text.size()) {
    const bool boundary = i == 0 || !cp::WordChar(text[i - 1]);
    bool done = false;
    // "access_token" : "value"
    if (text[i] == '"') {
      for (const auto key : kJsonTokenKeys) {
        if (!cp::KeyAt(text, i + 1, key) || i + 1 + key.size() >= text.size() || text[i + 1 + key.size()] != '"')
          continue;
        auto at = i + key.size() + 2;
        while (at < text.size() && (text[at] == ' ' || text[at] == '\t' || text[at] == '\r' || text[at] == '\n')) ++at;
        if (at >= text.size() || text[at] != ':') break;
        ++at;
        while (at < text.size() && (text[at] == ' ' || text[at] == '\t' || text[at] == '\r' || text[at] == '\n')) ++at;
        if (at >= text.size() || text[at] != '"') break;
        const auto start = at + 1;
        const auto end = text.find('"', start);
        if (end == std::string_view::npos || end == start) break;
        out.append(text.substr(i, start - i));
        out += cp::kRedacted;
        i = end;
        done = true;
        break;
      }
    } else if (boundary) {
      // access_token=value, -AUTH_PASSWORD=value, -epicuserid=value
      for (const auto key : kParamTokenKeys) {
        const auto value = i + key.size() + 1;
        if (!cp::KeyAt(text, i, key) || value > text.size() || text[value - 1] != '=') continue;
        auto end = value;
        if (end < text.size() && text[end] == '"') {
          // A quoted value ("...") goes whole, to its closing quote or the end of its line.
          ++end;
          while (end < text.size() && text[end] != '"' && text[end] != '\r' && text[end] != '\n') ++end;
          if (end < text.size() && text[end] == '"') ++end;
        } else {
          while (end < text.size() && !cp::TokenValueEnd(text[end])) ++end;
        }
        if (end == value) break;
        out.append(text.substr(i, value - i));
        out += cp::kRedacted;
        i = end;
        done = true;
        break;
      }
      // -epicusername=value / -epicusername="Probe Player" / -epicusername=\"Probe Player\"
      if (!done && cp::KeyAt(text, i, "epicusername=")) {
        const auto value = i + 13;
        // "-epicusername=Probe Player" or Wine's \"-epicusername=Probe Player\": the quote opens before the key, so
        // the name runs to the closing quote.
        const bool arg_quoted = i >= 2 && text[i - 1] == '-' && text[i - 2] == '"';
        const bool arg_escaped = arg_quoted && i >= 3 && text[i - 3] == '\\';
        if (text.substr(value, cp::kRedacted.size()) == cp::kRedacted) {
          out.append(text.substr(i, 13 + cp::kRedacted.size()));
          i = value + cp::kRedacted.size();
          done = true;
        } else if (arg_quoted && value < text.size() && text[value] != '"' &&
                   !(text[value] == '\\' && value + 1 < text.size() && text[value + 1] == '"')) {
          auto end = value;
          while (end < text.size() && text[end] != '\r' && text[end] != '\n') {
            // A quote inside the name is \" in the argument, and \\\" once Wine escapes the argument's own quotes.
            if (!arg_escaped && text.substr(end, 2) == "\\\"") {
              end += 2;
              continue;
            }
            if (arg_escaped && text.substr(end, 4) == "\\\\\\\"") {
              end += 4;
              continue;
            }
            // Escaped, a bare quote ends it too (a cut-off line), as it does after =\".
            if (text[end] == '"' || (arg_escaped && text[end] == '\\' && end + 1 < text.size() && text[end + 1] == '"'))
              break;
            ++end;
          }
          out.append(text.substr(i, 13));
          out += cp::kRedacted;
          i = end;
          done = true;
        } else if (value < text.size() && text[value] == '"') {
          auto end = value + 1;
          while (end < text.size() && text[end] != '"' && text[end] != '\r' && text[end] != '\n') {
            // An escape never reaches past the line: a cut-off value ends with its line.
            if (text[end] == '\\' && end + 1 < text.size() && text[end + 1] != '\r' && text[end + 1] != '\n') end += 2;
            else ++end;
          }
          if (end < text.size() && text[end] == '"') ++end;
          out.append(text.substr(i, 13));
          out += cp::kRedacted;
          i = end;
          done = true;
        } else if (value + 1 < text.size() && text[value] == '\\' && text[value + 1] == '"') {
          auto end = value + 2;
          while (end < text.size() && text[end] != '\r' && text[end] != '\n') {
            if (text[end] == '\\' && end + 1 < text.size() && text[end + 1] == '"') {
              end += 2;
              break;
            }
            if (text[end] == '"') break;
            ++end;
          }
          out.append(text.substr(i, 13));
          out += cp::kRedacted;
          i = end;
          done = true;
        } else {
          // Unquoted: the launcher quotes a name only for a space, a tab or a quote, so anything else (' , ; # & ...)
          // is part of it. Wine's trace writes a non-ASCII name as \XXXX escapes, so a backslash stays part of the
          // value unless it starts Wine's escaped quote.
          auto end = value;
          while (end < text.size()) {
            const char c = text[end];
            if (c == '\\') {
              if (end + 1 < text.size() && text[end + 1] == '"') break;
            } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v' || c == '"') {
              break;
            }
            ++end;
          }
          if (end > value) {
            out.append(text.substr(i, 13));
            out += cp::kRedacted;
            i = end;
            done = true;
          }
        }
      }
      // Standalone Epic eg1~ JWT token.
      if (!done && cp::KeyAt(text, i, "eg1~") && text.substr(i + 4, cp::kRedacted.size()) != cp::kRedacted) {
        auto end = i + 4;
        while (end < text.size() && cp::SignedValueChar(text[end])) ++end;
        if (end - (i + 4) >= 8) {
          out.append(text.substr(i, 4));
          out += cp::kRedacted;
          i = end;
          done = true;
        }
      }
      // code=, token=, wsSecret=: a long signed value.
      for (std::size_t k = 0; !done && k < sizeof(kSignedKeys) / sizeof(kSignedKeys[0]); ++k) {
        const auto key = kSignedKeys[k];
        if (!cp::KeyAt(text, i, key)) continue;
        const auto value = i + key.size();
        auto end = value;
        bool word_only = true;  // lowercase letters, '_' and '-': one of Playden's own error codes
        while (end < text.size() && cp::SignedValueChar(text[end])) {
          if (!((text[end] >= 'a' && text[end] <= 'z') || text[end] == '_' || text[end] == '-')) word_only = false;
          ++end;
        }
        if (end - value < 16 || word_only) break;
        out.append(text.substr(i, value - i));
        out += cp::kRedacted;
        i = end;
        done = true;
      }
    }
    if (!done) out.push_back(text[i++]);
  }
  return RedactRockstarAccount(out);
}

}  // namespace playden::diagnostics
