/**
 * @file lumenaiskills.cpp
 * @brief Skills: a routine taught once and carried out on request, step by checked step.
 *
 * $LicenseInfo:firstyear=2026&license=fsviewerlgpl$
 * Lumen Viewer Source Code
 * Copyright (C) 2026, Catten Carter
 * Based on the Phoenix Firestorm Viewer, Copyright (C) 2026,
 * The Phoenix Firestorm Project, Inc.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * http://www.firestormviewer.org
 * $/LicenseInfo$
 */

#include "llviewerprecompiledheaders.h"

#include "lumenaiskills.h"

#include "llagent.h"
#include "llappviewer.h"   // gLoggedInTime
#include "llavatarnamecache.h"
#include "llapp.h"
#include "llappearancemgr.h"
#include "llcoros.h"
#include "lldir.h"
#include "lleventcoro.h"
#include "llfile.h"
#include "llinventoryfunctions.h"
#include "llinventorymodel.h"
#include "llinventorymodelbackgroundfetch.h"
#include "llinventoryobserver.h"
#include "llnotifications.h"
#include "llsdjson.h"
#include "llcorehttputil.h"
#include "llnotificationsutil.h"
#include "llsecapi.h"
#include "lluri.h"
#include "llstartup.h"
#include "lltimer.h"
#include "lltoolpie.h"   // the click that sat the user down, while teaching
#include "llviewerinventory.h"
#include "llviewerobject.h"
#include "llviewerobjectlist.h"
#include "llvoavatarself.h"
#include "llviewerjointattachment.h"
#include "llviewerparcelmgr.h"
#include "llparcel.h"
#include "llviewerregion.h"
#include "message.h"
#include "llcircuit.h"
#include "llregionflags.h"
#include "lumenaichat.h"
#include "lumenaictl.h"
#include "lumenfolders.h"

#include <boost/json.hpp>

#include <algorithm>
#include <cctype>
#include <ctime>
#include <functional>
#include <regex>
#include <set>
#include <sstream>

namespace
{
    // The runner's own calls skip the viewer's per-act questions: the skill as
    // a whole is what the person approved. Set only around one call, by a
    // scope guard (StepFlag), and it counts only inside the coroutine that
    // set it: a step can start somebody else's coroutine that pauses while
    // the flag is still on, and a socket call or the away reply landing in
    // that gap is not the skill's (the review, 2026-10-06).
    bool gStepRunning = false;
    std::string gStepCoro;   //< the coroutine whose call it is

    const char* const CARD_HEADER = "Lumen skill 1";
    const char* const TOOL_PREFIX = "skill_";
    // A # name, as the viewer's own folders have: the assistant's ordinary
    // inventory tools leave every # folder inside #Lumen alone.
    const char* const SKILLS_FOLDER = "#Skills";
    const char* const LAST_GOOD_FILE = "lumen_skills_last_good.json";
    const char* const TRUSTED_FILE   = "lumen_skills_trusted.json";
    // The card versions save_skill wrote, after the user saw and allowed them.
    const char* const OWN_FILE       = "lumen_skills_own.json";

    // A finished run is handed back again for this long, so a caller that
    // asks twice gets the same answer instead of a second run.
    const F64 RESULT_KEEPS = 300.0;
    // How long one wait may last when a step does not say.
    const F64 DEFAULT_WAIT = 30.0;
    const F64 LONGEST_WAIT = 300.0;

    /**
     * One letter in lower case, by table. utf8str_tolower() ends in towlower(),
     * which follows the C locale -- and the viewer never sets one, so on a Mac
     * 'Ä' stayed 'Ä' and no Cyrillic letter changed at all (the review,
     * 2026-10-06). Latin-1, Latin Extended-A, Greek and Cyrillic; anything
     * else is left as it is.
     */
    llwchar lowerLetter(llwchar c)
    {
        if (c < 0x80) return (c >= 'A' && c <= 'Z') ? (llwchar)(c + 0x20) : c;
        if (c < 0x100)   // Latin-1: U+00C0 to U+00DE, but not the multiplication sign
            return (c >= 0xC0 && c <= 0xDE && c != 0xD7) ? (llwchar)(c + 0x20) : c;
        if (c <= 0x17F)  // Latin Extended-A: pairs, the capital first
        {
            if (c == 0x130) return (llwchar)'i';      // capital I with a dot, as in Turkish
            if (c == 0x178) return (llwchar)0xFF;     // capital Y with a diaeresis
            if (c <= 0x137 || (c >= 0x14A && c <= 0x177))
                return (c % 2 == 0) ? (llwchar)(c + 1) : c;
            if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E))
                return (c % 2 == 1) ? (llwchar)(c + 1) : c;
            return c;
        }
        if (c >= 0x370 && c <= 0x3FF)   // Greek, the accented capitals too
        {
            if (c == 0x386) return (llwchar)0x3AC;                    // the accented alpha
            if (c >= 0x388 && c <= 0x38A) return (llwchar)(c + 0x25); // epsilon, eta, iota
            if (c == 0x38C) return (llwchar)0x3CC;                    // omicron
            if (c == 0x38E || c == 0x38F) return (llwchar)(c + 0x3F); // upsilon, omega
            if (c >= 0x391 && c <= 0x3AB && c != 0x3A2) return (llwchar)(c + 0x20);
            // Final sigma is sigma: a word in capitals ends in a capital sigma,
            // which lowers to the middle form, and the same word typed ends in
            // the final one.
            if (c == 0x3C2) return (llwchar)0x3C3;
            return c;
        }
        if (c >= 0x400 && c <= 0x4FF)   // Cyrillic
        {
            if (c <= 0x40F) return (llwchar)(c + 0x50);   // U+0400 to U+040F
            if (c <= 0x42F) return (llwchar)(c + 0x20);   // U+0410 to U+042F, the alphabet
            if ((c >= 0x460 && c <= 0x481) || (c >= 0x48A && c <= 0x4BF) || c >= 0x4D0)
                return (c % 2 == 0) ? (llwchar)(c + 1) : c;
            if (c == 0x4C0) return (llwchar)0x4CF;
            if (c >= 0x4C1 && c <= 0x4CE) return (c % 2 == 1) ? (llwchar)(c + 1) : c;
            return c;
        }
        if (c == 0x1E9E) return (llwchar)0xDF;   // capital sharp s
        return c;
    }

    /** Lowercase for every alphabet, not only English: "Wähle" and "WÄHLE" match. */
    std::string lower(const std::string& s)
    {
        bool plain = true;
        for (unsigned char c : s)
        {
            if (c >= 0x80) { plain = false; break; }
        }
        if (plain)   // most names, every kind and key: no need to go wide
        {
            std::string out(s);
            for (char& c : out)
            {
                if (c >= 'A' && c <= 'Z') c = (char)(c + ('a' - 'A'));
            }
            return out;
        }
        LLWString wide = utf8str_to_wstring(s);
        for (llwchar& c : wide) c = lowerLetter(c);
        return wstring_to_utf8str(wide);
    }

    std::string trim(const std::string& s)
    {
        const size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return std::string();
        const size_t b = s.find_last_not_of(" \t\r\n");
        return s.substr(a, b - a + 1);
    }

    std::string toJson(const LLSD& v)
    {
        return boost::json::serialize(LlsdToJson(v));
    }

    bool fromJson(const std::string& text, LLSD& out, std::string& error)
    {
        boost::system::error_code ec;
        boost::json::value jv = boost::json::parse(text, ec);
        if (ec)
        {
            error = ec.message();
            return false;
        }
        out = LlsdFromJson(jv);
        return true;
    }

    /** Words, or a pattern with * and ?, matched without regard to case. */
    bool globMatch(const char* p, const char* s)
    {
        if (!*p) return !*s;
        if (*p == '*') return globMatch(p + 1, s) || (*s && globMatch(p, s + 1));
        if (*s && (*p == '?' || *p == *s)) return globMatch(p + 1, s + 1);
        return false;
    }
    bool nameMatches(const std::string& name, const std::string& pattern)
    {
        const std::string n = lower(name), p = lower(trim(pattern));
        if (p.empty()) return false;
        if (p.find_first_of("*?") != std::string::npos) return globMatch(p.c_str(), n.c_str());
        // Every word of the pattern somewhere in the name, in any order -- the
        // way inventory search reads "una skirt".
        size_t at = 0;
        while (at < p.size())
        {
            const size_t end = p.find(' ', at);
            const std::string w = p.substr(at, end == std::string::npos ? std::string::npos : end - at);
            if (!w.empty() && n.find(w) == std::string::npos) return false;
            if (end == std::string::npos) break;
            at = end + 1;
        }
        return true;
    }
    /**
     * Whether an offer's owner is the one a step names: "me", or a person by
     * account name ("Catten Carter", "catten.carter", "bob123 Resident") --
     * never by display name, which anybody can set to anything. False while
     * the name is not known yet; asking puts it on the way, so the next look
     * round has it. A herbs barrel's storage belongs to the one who set it up,
     * not to everyone it hands herbs to (the author, 2026-10-07).
     */
    bool ownerIs(const LLUUID& id, const std::string& owner)
    {
        const std::string want = lower(trim(owner));
        if (id.isNull() || want.empty()) return false;
        if (want == "me") return id == gAgentID;
        LLAvatarName av;
        if (!LLAvatarNameCache::get(id, &av)) return false;
        std::string legacy = lower(trim(av.getUserName()));
        const std::string resident = " resident";
        if (legacy.size() > resident.size() && legacy.compare(legacy.size() - resident.size(), resident.size(), resident) == 0
            && want.find(' ') == std::string::npos)
            legacy.erase(legacy.size() - resident.size());
        return want == legacy || want == lower(trim(av.getAccountName()));
    }
    /** How a question names whose objects a step accepts from: "me", or a person. */
    std::string ownerWords(const std::string& owner)
    {
        const std::string o = trim(owner);
        return lower(o) == "me" ? std::string("your own objects") : "objects owned by " + utf8str_truncate(o, 60);
    }
    /** "*": a pattern every name fits, which a question words as "anything". */
    bool matchesAnything(const std::string& pattern)
    {
        const std::string p = trim(pattern);
        return !p.empty() && p.find_first_not_of('*') == std::string::npos;
    }
    /** The words a fuzzy search is given for a pattern: its letters without the wildcards. */
    std::string patternWords(const std::string& pattern)
    {
        std::string w;
        for (char c : pattern) w += (c == '*' || c == '?') ? ' ' : c;
        return trim(w);
    }

    // ---- values: {sickness}, {recipe.potion}, {herb1.item_id} ---------------

    /** {sickness} and {recipe.herbs.0} are values; {4} and {1,2} in a pattern are not. */
    bool isRef(const std::string& inner)
    {
        const std::string t = trim(inner);
        if (t.empty() || !(std::isalpha((unsigned char)t[0]) || t[0] == '_')) return false;
        return std::all_of(t.begin(), t.end(), [](unsigned char c)
                           { return std::isalnum(c) || c == '_' || c == '.'; });
    }

    bool lookupPath(const LLSD& vars, const std::string& path, LLSD& out)
    {
        LLSD cur = vars;
        size_t at = 0;
        while (true)
        {
            const size_t dot = path.find('.', at);
            const std::string part = trim(path.substr(at, dot == std::string::npos ? std::string::npos : dot - at));
            if (part.empty()) return false;
            // An index is digits only, and few enough that strtoul cannot
            // overflow: std::stoi threw on eleven digits, nothing caught it,
            // and {found.items.10000000000} took the viewer down (the review,
            // 2026-10-06).
            if (cur.isMap() && cur.has(part)) cur = cur[part];
            else if (cur.isArray() && part.size() <= 9
                     && std::all_of(part.begin(), part.end(), [](unsigned char c) { return std::isdigit(c) != 0; })
                     && strtoul(part.c_str(), nullptr, 10) < (unsigned long)cur.size())
                cur = cur[(size_t)strtoul(part.c_str(), nullptr, 10)];
            else return false;
            if (dot == std::string::npos) break;
            at = dot + 1;
        }
        out = cur;
        return true;
    }

    /** The names a value refers to, for checking a card before it is used. */
    void namesIn(const LLSD& v, std::set<std::string>& out)
    {
        if (v.isString())
        {
            const std::string s = v.asString();
            size_t at = 0;
            while ((at = s.find('{', at)) != std::string::npos)
            {
                const size_t end = s.find('}', at);
                if (end == std::string::npos) break;
                if (!isRef(s.substr(at + 1, end - at - 1))) { at = end + 1; continue; }
                std::string name = trim(s.substr(at + 1, end - at - 1));
                const size_t dot = name.find('.');
                if (dot != std::string::npos) name = name.substr(0, dot);
                if (!name.empty()) out.insert(name);
                at = end + 1;
            }
        }
        else if (v.isArray())
        {
            for (LLSD::array_const_iterator it = v.beginArray(); it != v.endArray(); ++it) namesIn(*it, out);
        }
        else if (v.isMap())
        {
            for (LLSD::map_const_iterator it = v.beginMap(); it != v.endMap(); ++it) namesIn(it->second, out);
        }
    }

    /**
     * Fill in {name} from what is known. A string that is nothing but one
     * {name} becomes that value itself (a map stays a map); anything else is
     * text with the values written in. `missing` names the first one unknown.
     */
    LLSD resolve(const LLSD& v, const LLSD& vars, std::string& missing)
    {
        if (v.isString())
        {
            const std::string s = v.asString();
            if (s.size() > 2 && s.front() == '{' && s.back() == '}'
                && s.find('{', 1) == std::string::npos && isRef(s.substr(1, s.size() - 2)))
            {
                LLSD out;
                if (lookupPath(vars, s.substr(1, s.size() - 2), out)) return out;
                if (missing.empty()) missing = s;
                return LLSD();
            }
            std::string res;
            size_t at = 0;
            while (true)
            {
                const size_t open = s.find('{', at);
                if (open == std::string::npos) { res += s.substr(at); break; }
                const size_t close = s.find('}', open);
                if (close == std::string::npos) { res += s.substr(at); break; }
                res += s.substr(at, open - at);
                if (!isRef(s.substr(open + 1, close - open - 1)))
                {
                    res += s.substr(open, close - open + 1);   // literal, as in \d{4}
                    at = close + 1;
                    continue;
                }
                LLSD val;
                if (lookupPath(vars, s.substr(open + 1, close - open - 1), val))
                {
                    res += val.isMap() && val.has("name") ? val["name"].asString() : val.asString();
                }
                else if (missing.empty())
                {
                    missing = s.substr(open, close - open + 1);
                }
                at = close + 1;
            }
            return res;
        }
        if (v.isArray())
        {
            LLSD out = LLSD::emptyArray();
            for (LLSD::array_const_iterator it = v.beginArray(); it != v.endArray(); ++it)
                out.append(resolve(*it, vars, missing));
            return out;
        }
        if (v.isMap())
        {
            LLSD out = LLSD::emptyMap();
            for (LLSD::map_const_iterator it = v.beginMap(); it != v.endMap(); ++it)
                out[it->first] = resolve(it->second, vars, missing);
            return out;
        }
        return v;
    }

    // ---- dates in names: "Mint (exp 2026-10-12)" -----------------------------

    /** Today as yyyymmdd, on Second Life's clock (Pacific) unless told UTC. */
    S32 today(const std::string& timezone)
    {
        const time_t now = time_corrected();
        struct tm* t = lower(timezone) == "utc" ? gmtime(&now)
                                                 : utc_to_pacific_time(now, is_daylight_savings());
        if (!t) return 0;
        return (t->tm_year + 1900) * 10000 + (t->tm_mon + 1) * 100 + t->tm_mday;
    }

    /** "YYYY-MM-DD", "DD/MM/YYYY", "MM.DD.YY" -- the order of the parts, and a pattern for them. */
    bool dateFormat(const std::string& format, std::string& pattern, std::vector<char>& order, std::string& error)
    {
        pattern.clear();
        order.clear();
        const std::string f = format.empty() ? std::string("YYYY-MM-DD") : format;
        for (size_t i = 0; i < f.size(); )
        {
            if (f.compare(i, 4, "YYYY") == 0) { pattern += "(\\d{4})"; order.push_back('Y'); i += 4; }
            else if (f.compare(i, 2, "YY") == 0) { pattern += "(\\d{2})"; order.push_back('y'); i += 2; }
            else if (f.compare(i, 2, "MM") == 0) { pattern += "(\\d{1,2})"; order.push_back('M'); i += 2; }
            else if (f.compare(i, 2, "DD") == 0) { pattern += "(\\d{1,2})"; order.push_back('D'); i += 2; }
            else
            {
                const char c = f[i++];
                if (std::isalnum((unsigned char)c)) pattern += c;
                else { pattern += '\\'; pattern += c; }
            }
        }
        if (std::find(order.begin(), order.end(), 'M') == order.end()
            || std::find(order.begin(), order.end(), 'D') == order.end()
            || (std::find(order.begin(), order.end(), 'Y') == order.end()
                && std::find(order.begin(), order.end(), 'y') == order.end()))
        {
            error = "a date format needs a year, a month and a day, like YYYY-MM-DD";
            return false;
        }
        return true;
    }

    /** The date written in a name, as yyyymmdd; 0 when there is none. */
    S32 dateIn(const std::string& name, const LLSD& spec)
    {
        std::string pattern, error;
        std::vector<char> order;
        if (!dateFormat(spec["format"].asString(), pattern, order, error)) return 0;
        try
        {
            std::string text = name;
            if (spec.has("pattern") && !spec["pattern"].asString().empty())
            {
                // The card's own pattern finds where the date is; its first
                // group is the date, read by the format.
                std::smatch m;
                const std::regex around(spec["pattern"].asString(), std::regex::icase);
                if (!std::regex_search(name, m, around) || m.size() < 2) return 0;
                text = m[1].str();
            }
            std::smatch m;
            if (!std::regex_search(text, m, std::regex(pattern))) return 0;
            S32 y = 0, mo = 0, d = 0;
            for (size_t i = 0; i < order.size() && i + 1 < m.size(); ++i)
            {
                const S32 n = std::stoi(m[i + 1].str());
                switch (order[i])
                {
                    case 'Y': y = n; break;
                    case 'y': y = 2000 + n; break;
                    case 'M': mo = n; break;
                    case 'D': d = n; break;
                }
            }
            if (mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
            return y * 10000 + mo * 100 + d;
        }
        catch (const std::exception&)
        {
            return 0;
        }
    }

    // ---- the card --------------------------------------------------------------

    struct BlockRule
    {
        const char* name;
        std::vector<const char*> required;
        const char* plain;   // for the summary when a step says nothing of itself
    };
    const std::vector<BlockRule>& blockRules()
    {
        static const std::vector<BlockRule> rules = {
            { "lookup",          { "table", "key", "as" }, "look up {key} in the {table} list" },
            { "find_item",       { "name", "as" },         "find {name}" },
            { "touch",           { "object" },             "click {object}" },
            { "dialog",          { "text", "press" },      "when the menu saying \"{text}\" comes up, press \"{press}\"" },
            { "rez",             { "item", "as" },         "rez {item}" },
            { "wait_for_object", { "name", "as" },         "wait for \"{name}\" to appear" },
            { "take",            { "object" },             "pick up {object}" },
            { "verify",          { "item" },               "check that {item} is in the inventory" },
            { "accept_offer",    { "from" },               "accept what {from} offers" },
            { "sit",             { "object" },             "sit on {object}" },
            { "stand",           { },                      "stand up" },
            { "web_call",        { "url" },                "call {url}" },
            { "say",             { "text" },               "say: {text}" },
            { "clear_away",      { },                      "put what it rezzed in the Trash" },
        };
        return rules;
    }
    const BlockRule* blockRule(const std::string& name)
    {
        for (const BlockRule& r : blockRules())
            if (name == r.name) return &r;
        return nullptr;
    }

    std::string slugFor(const std::string& name)
    {
        // A tool name may only be plain letters, so a skill named in German or
        // Danish keeps a readable name: "Trank für Fieber" -> trank_fuer_fieber.
        static const std::pair<const char*, const char*> letters[] = {
            { "\xc3\xa4", "ae" }, { "\xc3\xb6", "oe" }, { "\xc3\xbc", "ue" }, { "\xc3\x9f", "ss" },
            { "\xc3\xa6", "ae" }, { "\xc3\xb8", "oe" }, { "\xc3\xa5", "aa" },
            { "\xc3\xa9", "e" },  { "\xc3\xa8", "e" },  { "\xc3\xaa", "e" },  { "\xc3\xab", "e" },
            { "\xc3\xa1", "a" },  { "\xc3\xa0", "a" },  { "\xc3\xa2", "a" },  { "\xc3\xa7", "c" },
            { "\xc3\xb1", "n" },  { "\xc3\xad", "i" },  { "\xc3\xae", "i" },  { "\xc3\xaf", "i" },
            { "\xc3\xb3", "o" },  { "\xc3\xb4", "o" },  { "\xc3\xba", "u" },  { "\xc3\xbb", "u" },
            { "\xc3\xb9", "u" } };
        std::string plain = lower(name);
        for (const auto& l : letters)
        {
            for (size_t at = plain.find(l.first); at != std::string::npos; at = plain.find(l.first, at))
            {
                plain.replace(at, strlen(l.first), l.second);
                at += strlen(l.second);
            }
        }
        std::string s;
        for (unsigned char c : plain)
        {
            if (std::isalnum(c)) s += (char)c;
            else if (!s.empty() && s.back() != '_') s += '_';
        }
        while (!s.empty() && s.back() == '_') s.pop_back();
        // Short: hosts allow a tool name 64 characters, and Claude Code puts
        // "mcp__second_life__" in front of it.
        if (s.size() > 32) s.resize(32);
        while (!s.empty() && s.back() == '_') s.pop_back();
        // A name with no Latin letters at all still needs a name of its own.
        if (s.size() < 3) s = llformat("%08x", (U32)std::hash<std::string>()(name));
        return s;
    }

    /** How a step is put to the person: its own words if it has some. */
    std::string stepWords(const LLSD& step)
    {
        if (step.has("about") && !step["about"].asString().empty()) return step["about"].asString();
        const BlockRule* rule = blockRule(step["do"].asString());
        if (!rule) return step["do"].asString();
        std::string out = rule->plain;
        for (const char* key : { "key", "table", "name", "text", "press", "item", "from", "url" })
        {
            const std::string token = std::string("{") + key + "}";
            const size_t at = out.find(token);
            if (at != std::string::npos) out.replace(at, token.size(), step[key].asString());
        }
        const size_t at = out.find("{object}");
        if (at != std::string::npos)
        {
            const LLSD& o = step["object"];
            std::string what = o.isMap()
                ? (o.has("worn") ? "the worn " + o["worn"].asString()
                   : o.has("near") ? "\"" + o["near"].asString() + "\" nearby"
                   : o["id"].asString())
                : o.asString();
            out.replace(at, 8, what);
        }
        return out;
    }

    // ---- a call through the viewer's own front door -----------------------------

    /** gStepRunning on for one call, in this coroutine, and back off however the call ends. */
    struct StepFlag
    {
        StepFlag() : mWas(gStepRunning), mWasCoro(gStepCoro)
        {
            gStepRunning = true;
            gStepCoro = LLCoros::getName();
        }
        ~StepFlag()
        {
            gStepRunning = mWas;
            gStepCoro = mWasCoro;
        }
        StepFlag(const StepFlag&) = delete;
        StepFlag& operator=(const StepFlag&) = delete;

        bool mWas;
        std::string mWasCoro;
    };

    /**
     * One of the endpoint's tools, as a person's assistant would call it -- so
     * every guard, the replay of a repeated request and the action log all
     * apply -- but with the viewer's per-act questions skipped. A reply that is
     * waiting on the region is asked for again, a quarter second apart.
     */
    LLSD callTool(const std::string& tool, LLSD args, const std::string& request_id, std::string& error)
    {
        static S32 next_id = 1;
        if (!request_id.empty()) args["request_id"] = request_id;
        LLSD req;
        req["jsonrpc"] = "2.0";
        req["id"] = next_id++;
        req["method"] = "tools/call";
        req["params"]["name"] = tool;
        req["params"]["arguments"] = args;
        const std::string body = toJson(req);

        const F64 give_up = LLTimer::getTotalSeconds() + 15.0;
        while (true)
        {
            if (!LumenAIControl::instanceExists())
            {
                error = "the viewer is closing";
                return LLSD();
            }
            std::string reply;
            {
                StepFlag flag;
                reply = LumenAIControl::instance().handleRequest(body);
            }

            LLSD r;
            std::string parse_error;
            if (!fromJson(reply, r, parse_error))
            {
                error = "the viewer gave an answer that could not be read";
                return LLSD();
            }
            if (r.has("error"))
            {
                error = r["error"]["message"].asString();
                return LLSD();
            }
            const LLSD result = r["result"];
            if (result["isError"].asBoolean())
            {
                error = result["content"][0]["text"].asString();
                if (error.empty()) error = "it failed";
                return LLSD();
            }
            const LLSD sc = result["structuredContent"];
            if (sc["settling"].asBoolean() && LLTimer::getTotalSeconds() < give_up)
            {
                llcoro::suspendUntilTimeout(0.25f);
                continue;
            }
            if (sc["waiting_for_user"].asBoolean())
            {
                error = "the viewer wanted to ask the user first, which a skill does not do";
                return LLSD();
            }
            return sc;
        }
    }

    /**
     * Teaching starting and stopping: in the Assistant, or, when its window is
     * hidden, as a notice on the screen. Watching what the user does is never
     * silent (the review of the fixes, 2026-10-06).
     */
    void teachNotice(const std::string& line)
    {
        if (LumenAIChatFloater::postFromViewer(std::string(), line)) return;
        LLSD args;
        args["MESSAGE"] = line;
        LLNotificationsUtil::add("SystemMessageTip", args);
    }

    void progress(const std::string& note)
    {
        if (!LumenAIChatFloater::postFromViewer(std::string(), note))
        {
            // Nobody saw it, and the log is no place for it either: a line
            // names the person's items and objects and the inputs they gave,
            // and a `say` line can quote a web answer. The runner logs "step
            // N/M <kind>" for each step; the words only with LumenAITest on
            // (the review, 2026-10-06).
            LL_DEBUGS("LumenAITest") << "SKILL " << note << LL_ENDL;
        }
    }
}

// =============================================================================

struct LumenAISkills::Run
{
    enum State { RUNNING, DONE, FAILED, STOPPED };

    std::string key;
    Skill       skill;
    LLSD        inputs, vars;
    S32         step = 0;
    State       state = RUNNING;
    std::string failure;
    std::vector<std::string> said;
    F64         started = 0.0, finished = 0.0;
    bool        stop = false;
    bool        collected = false;   //< its ending has been handed back; the same request runs again
    std::set<LLUUID> roots_before, dialogues_before, answered;
    std::map<LLUUID, std::string> rezzed;   //< what this run rezzed, with the item's name
    std::map<LLUUID, F64> rezzed_at;        //< and when it arrived
    U64 region = 0;                         //< the region it began in, by handle
    // Items that came into the inventory, and when. The step that finds one
    // uses it up, so a second verify waits for a second potion.
    struct Arrival
    {
        LLUUID      id;
        std::string name;
        F64         at = 0.0;
        // Used up by one step of each kind: a second verify waits for a second
        // potion, but verify after accept_offer still sees the one just kept.
        bool        verified = false, offered = false;
    };
    std::vector<Arrival> arrived;
    time_t      started_utc = 0;       //< on the server's clock, as an item's creation date is
    bool        all_fetched = false;   //< the whole inventory had loaded when it started

    bool stopped() const
    {
        return stop || !LumenAIControl::instanceExists()
            || LLStartUp::getStartupState() < STATE_STARTED || LLApp::isExiting();
    }
    bool moved = false;      //< a teleport or a crossing happened in the middle of a step
    bool not_started = false;  //< refused before its first step (the land)
    /** Somewhere else than where it began: a teleport, a crossing, a region restart. */
    bool elsewhere() const
    {
        LLViewerRegion* now = gAgent.getRegion();
        return !now || (region && now->getHandle() != region)
            || gAgent.getTeleportState() != LLAgent::TELEPORT_NONE;
    }
    /**
     * Wait for `seconds`, or less if asked to stop. False when stopped -- or
     * moved: checked only between steps, a teleport during a minute's wait
     * left the step waiting on in the new region, where a thing of the same
     * name could have answered it (the beta grid, 2026-10-07).
     */
    bool pause(F64 seconds)
    {
        const F64 until = LLTimer::getTotalSeconds() + seconds;
        while (LLTimer::getTotalSeconds() < until)
        {
            if (stopped()) return false;
            if (region && elsewhere()) { moved = true; return false; }
            llcoro::suspendUntilTimeout((F32)llmin(0.25, until - (F64)LLTimer::getTotalSeconds() + 0.01));
        }
        return !stopped() && !moved;
    }
};

class LumenSkillsObserver : public LLInventoryObserver
{
public:
    void changed(U32 mask) override
    {
        if (!LumenAISkills::instanceExists()) return;
        LumenAISkills& self = LumenAISkills::instance();

        // What arrives while a skill runs is how `verify` knows it worked. The
        // inventory also calls an item "added" when it is merely loaded -- the
        // background fetch, a folder opened -- and an old potion fetched soon
        // after login passed the verify of a brew that had failed (the review,
        // 2026-10-06). So an item counts only when it was made after the run
        // started, or when the whole inventory had loaded by then and nothing
        // can arrive by being fetched. Never a link, never the Library.
        if ((mask & LLInventoryObserver::ADD) && self.mRun && self.mRun->state == LumenAISkills::Run::RUNNING)
        {
            LumenAISkills::Run& run = *self.mRun;
            for (const LLUUID& id : gInventory.getAddedIDs())
            {
                LLViewerInventoryItem* item = gInventory.getItem(id);
                if (!item || item->getIsLinkType()) continue;
                if (gInventory.isObjectDescendentOf(id, gInventory.getLibraryRootFolderID())) continue;
                // A minute's grace for the two clocks.
                if (!run.all_fetched && item->getCreationDate() < run.started_utc - 60) continue;
                LumenAISkills::Run::Arrival a;
                a.id = id;
                a.name = item->getName();
                a.at = LLTimer::getTotalSeconds();
                run.arrived.push_back(a);
            }
        }

        // While teaching: what came into the inventory, for the model to see.
        if ((mask & LLInventoryObserver::ADD) && self.mTeaching) self.noteArrivals();

        // A card in the skills folder added, changed, renamed or taken away.
        const LLUUID folder = self.skillsFolder();
        bool ours = false;
        for (const LLUUID& id : gInventory.getChangedIDs())
        {
            if (id == folder) { ours = true; break; }
            if (LLViewerInventoryItem* item = gInventory.getItem(id))
            {
                if (folder.notNull() && item->getParentUUID() == folder) { ours = true; break; }
            }
            if (LLViewerInventoryCategory* cat = gInventory.getCategory(id))
            {
                if (cat->getName() == SKILLS_FOLDER) { ours = true; break; }
            }
        }
        // A card moved out leaves no trace in the folder; any skill whose card
        // is no longer in it is a reason to read again too. Against what the
        // card held when it was read, not the version that runs: a refused
        // card runs its last good version, and compared with that it read
        // again on every inventory change (the review, 2026-10-06).
        if (!ours)
        {
            for (const LumenAISkills::Skill& s : self.mSkills)
            {
                LLViewerInventoryItem* item = gInventory.getItem(s.item_id);
                if (!item || item->getParentUUID() != folder || item->getAssetUUID() != s.card_asset_id)
                {
                    ours = true;
                    break;
                }
            }
        }
        if (ours) self.scheduleReload();
    }
};

// =============================================================================

LumenAISkills::LumenAISkills() {}

LumenAISkills::~LumenAISkills()
{
    // The inventory model deletes its observers itself at logout, before
    // singletons go; one still registered is ours to remove.
    if (mObserver && gInventory.containsObserver(mObserver))
    {
        gInventory.removeObserver(mObserver);
        delete mObserver;
    }
    mObserver = nullptr;
}

// static
bool LumenAISkills::stepRunning()
{
    // Only inside the runner's own call, in its own coroutine: see gStepCoro.
    return gStepRunning && !gStepCoro.empty() && LLCoros::getName() == gStepCoro;
}

// static
bool LumenAISkills::isSkillTool(const std::string& name)
{
    return name.compare(0, strlen(TOOL_PREFIX), TOOL_PREFIX) == 0;
}

const LumenAISkills::Skill* LumenAISkills::find(const std::string& tool) const
{
    for (const Skill& s : mSkills)
        if (s.tool == tool) return &s;
    return nullptr;
}

const LumenAISkills::Skill* LumenAISkills::findAny(const std::string& tool_or_name) const
{
    if (const Skill* s = find(trim(tool_or_name))) return s;
    for (const Skill& s : mSkills)
        if (lower(s.name) == lower(trim(tool_or_name)) || lower(s.card_name) == lower(trim(tool_or_name))) return &s;
    return nullptr;
}

std::vector<std::string> LumenAISkills::toolNames() const
{
    std::vector<std::string> out;
    for (const Skill& s : mSkills)
        if (!needsTrust(s)) out.push_back(s.tool);   // as toolDescriptors(): looked at first
    return out;
}

std::string LumenAISkills::toolForTrigger(const std::string& typed) const
{
    const std::string t = lower(trim(typed));
    if (t.empty()) return std::string();
    // Only a card the user has looked at: a stranger's card in the folder
    // would otherwise take over whatever phrase it names, before the model
    // sees the message (the review of the fixes, 2026-10-06).
    for (const Skill& s : mSkills)
        if (!s.trigger.empty() && lower(trim(s.trigger)) == t && !needsTrust(s)) return s.tool;
    return std::string();
}

// ---- reading a card -----------------------------------------------------------

namespace
{
    // Characters, not bytes, for the card's limits and for cutting text that
    // is shown: a 21-character Japanese name is 63 bytes and was refused as
    // too long, and a cut by bytes could end inside a letter (the review,
    // 2026-10-06).
    size_t charCount(const std::string& s)
    {
        return utf8str_to_wstring(s).size();
    }

    /** At most `count` whole characters, and "..." when anything was cut. */
    std::string cutChars(const std::string& s, size_t count)
    {
        const LLWString w = utf8str_to_wstring(s);
        if (w.size() <= count) return s;
        return wstring_to_utf8str(w.substr(0, count)) + "...";
    }
}

// static
bool LumenAISkills::parse(const std::string& text_in, Skill& out, std::string& error)
{
    std::string text = text_in;
    // The header first, on its own line; the JSON after it.
    const size_t first_end = text.find('\n');
    const std::string first = trim(text.substr(0, first_end));
    if (first != CARD_HEADER)
    {
        error = std::string("the first line must be \"") + CARD_HEADER + "\"";
        return false;
    }
    const std::string body = first_end == std::string::npos ? std::string() : text.substr(first_end + 1);
    LLSD read;
    std::string json_error;
    if (!fromJson(body, read, json_error) || !read.isMap())
    {
        error = "what follows the first line is not a readable skill (" +
                (json_error.empty() ? std::string("not a { ... } block") : json_error) +
                ") -- a hand edit may have broken it";
        return false;
    }
    // Read through a const copy: asking a writable LLSD for a field it lacks
    // ADDS it, empty, and the card would be written back with them.
    const LLSD card = read;

    Skill s;
    s.name = trim(card["name"].asString());
    s.about = trim(card["about"].asString());
    s.summary = trim(card["summary"].asString());
    s.trigger = trim(card["trigger"].asString());
    s.ask_first = !card.has("ask_first") || card["ask_first"].asBoolean();
    if (s.name.empty() || charCount(s.name) > 60)
    {
        error = "it needs a name of 1 to 60 characters";
        return false;
    }
    if (s.about.empty() || charCount(s.about) > 600)
    {
        error = "it needs an `about` saying when to use it, at most 600 characters";
        return false;
    }
    if (card.has("examples"))
    {
        if (!card["examples"].isArray()) { error = "`examples` must be a list of phrases"; return false; }
        for (LLSD::array_const_iterator it = card["examples"].beginArray(); it != card["examples"].endArray(); ++it)
        {
            if (s.examples.size() < 8 && !trim(it->asString()).empty()) s.examples.push_back(trim(it->asString()));
        }
    }

    std::set<std::string> known = { "today" };
    if (card.has("inputs"))
    {
        if (!card["inputs"].isArray()) { error = "`inputs` must be a list"; return false; }
        for (LLSD::array_const_iterator it = card["inputs"].beginArray(); it != card["inputs"].endArray(); ++it)
        {
            Input in;
            in.name = trim((*it)["name"].asString());
            in.about = trim((*it)["about"].asString());
            in.required = !it->has("required") || (*it)["required"].asBoolean();
            if (in.name.empty() || !std::all_of(in.name.begin(), in.name.end(),
                    [](unsigned char c) { return std::islower(c) || std::isdigit(c) || c == '_'; })
                || std::isdigit((unsigned char)in.name[0]))
            {
                error = "an input's name must be lowercase letters, digits and _, like \"sickness\"";
                return false;
            }
            if ((*it)["choices"].isArray())
            {
                for (LLSD::array_const_iterator c = (*it)["choices"].beginArray(); c != (*it)["choices"].endArray(); ++c)
                    if (!trim(c->asString()).empty()) in.choices.push_back(trim(c->asString()));
            }
            // The choices go to the model as they are, in the skill's tool, so
            // they are kept short -- a choice cut there would no longer match
            // (the review, 2026-10-06).
            if (in.choices.size() > 40
                || std::any_of(in.choices.begin(), in.choices.end(),
                               [](const std::string& c) { return charCount(c) > 80; }))
            {
                error = "the input \"" + in.name + "\" has more than 40 choices, or a choice longer than "
                        "80 characters";
                return false;
            }
            known.insert(in.name);
            s.inputs.push_back(in);
        }
    }
    if (card.has("tables"))
    {
        if (!card["tables"].isMap()) { error = "`tables` must be a set of named lists"; return false; }
        s.tables = card["tables"];
    }

    if (!card["steps"].isArray() || card["steps"].size() == 0)
    {
        error = "it has no steps -- each is an object whose \"do\" says what it does: say (with "
                "\"text\", a line in the conversation), touch, dialog, rez, sit, wait_for_object, "
                "take, verify, find_item, lookup, accept_offer, stand, web_call or clear_away";
        return false;
    }
    if (card["steps"].size() > 60)
    {
        error = "it has more than 60 steps";
        return false;
    }
    S32 n = 0;
    for (LLSD::array_const_iterator it = card["steps"].beginArray(); it != card["steps"].endArray(); ++it)
    {
        ++n;
        const LLSD& step = *it;
        const std::string what = step["do"].asString();
        if (what == "web_call")
        {
            const std::string url = trim(step["url"].asString());
            if (url.compare(0, 8, "https://") != 0 && url.compare(0, 1, "{") != 0)
            {
                error = llformat("step %d calls an address that is not https://, which a skill may not", n);
                return false;
            }
            // The author: only what the user could do themselves by clicking a
            // link or pasting the address into a browser -- a GET, with
            // everything in the address, and nothing sent that they cannot see.
            const std::string method = step.has("method") ? lower(step["method"].asString()) : std::string("get");
            if (method != "get" || step.has("json") || step.has("body") || step.has("headers"))
            {
                error = llformat("step %d sends more than an address: a skill's web call is only what "
                                 "a person could paste into a browser -- a GET, everything in the address", n);
                return false;
            }
            const std::string key_as = step.has("key_as") ? lower(step["key_as"].asString()) : std::string("query:key");
            if (key_as.compare(0, 6, "query:") != 0 || key_as.size() < 7)
            {
                error = llformat("step %d: a key can only go in the address, as key_as \"query:<name>\"", n);
                return false;
            }
            const std::string key = step["key"].asString();
            if (!key.empty() && !std::all_of(key.begin(), key.end(), [](unsigned char c)
                                             { return std::islower(c) || std::isdigit(c) || c == '_'; }))
            {
                error = llformat("step %d names its key \"%s\"; a key's name is lowercase letters, digits and _ "
                                 "-- the key itself is never in the card", n, key.c_str());
                return false;
            }
        }
        if (what == "give" || what == "pay" || what == "delete" || what == "remove")
        {
            error = llformat("step %d would %s, and a skill may never give, pay or delete -- clear_away "
                             "puts what the skill rezzed itself in the Trash", n, what.c_str());
            return false;
        }
        // The one removal there is (the author, 2026-10-07: the herbs barrel
        // left out after a potion): only what a rez step of this same card made,
        // named by that step's "as", or everything the run rezzed when no object
        // is given -- never anything found, worn or somebody else's.
        if (what == "clear_away" && step.has("object"))
        {
            const std::string ref = trim(step["object"].asString());
            const std::string inner = ref.size() > 2 && ref.front() == '{' && ref.back() == '}'
                                    ? trim(ref.substr(1, ref.size() - 2)) : std::string();
            bool rezzed_here = false;
            S32 m = 0;
            for (LLSD::array_const_iterator jt = card["steps"].beginArray(); jt != it && jt != card["steps"].endArray(); ++jt)
            {
                ++m;
                if ((*jt)["do"].asString() == "rez" && !inner.empty() && trim((*jt)["as"].asString()) == inner)
                    rezzed_here = true;
            }
            if (!rezzed_here)
            {
                error = llformat("step %d clears away \"%s\", which no rez step before it made -- clear_away "
                                 "removes only what the skill rezzed itself, named by that rez's \"as\"",
                                 n, ref.c_str());
                return false;
            }
        }
        const BlockRule* rule = blockRule(what);
        if (!rule)
        {
            // Said with what it CAN do: told only "not something a skill can
            // do", a model tried "reply", then "tell", then a card with no steps,
            // and gave up (2026-10-06, Claude Code, "a skill that says hej verden").
            std::string kinds;
            for (const BlockRule& r : blockRules())
            {
                if (!kinds.empty()) kinds += "; ";
                kinds += r.name;
                if (!r.required.empty())
                {
                    kinds += " (";
                    for (size_t i = 0; i < r.required.size(); ++i)
                    {
                        if (i) kinds += ", ";
                        kinds += r.required[i];
                    }
                    kinds += ")";
                }
            }
            error = llformat("step %d does \"%s\", which is not something a skill can do. A step's "
                             "\"do\" is one of: ", n, what.c_str()) + kinds
                  + " -- \"say\" shows a line in the conversation with the assistant";
            return false;
        }
        for (const char* key : rule->required)
        {
            if (!step.has(key) || (step[key].isString() && trim(step[key].asString()).empty()))
            {
                error = llformat("step %d (%s) needs `%s`", n, what.c_str(), key);
                return false;
            }
        }
        if (what == "touch" && step["object"].isMap() && step["object"].has("worn")
            && (!step.has("link") || !step.has("face")))
        {
            error = llformat("step %d clicks something worn without its link and face -- a HUD's "
                             "button is a part and a face; copy the step teaching noted (as_step)", n);
            return false;
        }
        // An object found by name needs a name: a click noted before the
        // object's name arrived was copied with "" and failed every run.
        for (const char* key : { "object", "from" })
        {
            const LLSD& ref = step[key];
            if (ref.isMap() && ref.has("near") && trim(ref["near"].asString()).empty())
            {
                error = llformat("step %d (%s) looks for an object with no name -- give the name it "
                                 "has in the world", n, what.c_str());
                return false;
            }
        }
        if (what == "lookup" && !s.tables.has(step["table"].asString()))
        {
            error = llformat("step %d looks in a table called \"%s\", and there is none", n,
                             step["table"].asString().c_str());
            return false;
        }
        if (what == "find_item" && step.has("date"))
        {
            std::string pattern, ferr;
            std::vector<char> order;
            if (!dateFormat(step["date"]["format"].asString(), pattern, order, ferr))
            {
                error = llformat("step %d: %s", n, ferr.c_str());
                return false;
            }
            if (step["date"].has("pattern"))
            {
                try { std::regex r(step["date"]["pattern"].asString()); }
                catch (const std::exception&)
                {
                    error = llformat("step %d's date pattern cannot be read", n);
                    return false;
                }
            }
        }
        // Nothing may be used before something gives it a value.
        std::set<std::string> used;
        LLSD without_as = step;
        without_as.erase("as");
        without_as.erase("about");
        namesIn(without_as, used);
        for (const std::string& u : used)
        {
            if (!known.count(u))
            {
                error = llformat("step %d uses {%s} before anything gives it a value", n, u.c_str());
                return false;
            }
        }
        if (step.has("as")) known.insert(trim(step["as"].asString()));
    }
    s.steps = card["steps"];
    s.card = card;
    s.tool = std::string(TOOL_PREFIX) + slugFor(s.name);
    if (s.summary.empty()) s.summary = plainSummary(s);
    out = s;
    return true;
}

// static
std::string LumenAISkills::plainSummary(const Skill& skill)
{
    std::string out;
    S32 n = 0;
    for (LLSD::array_const_iterator it = skill.steps.beginArray(); it != skill.steps.endArray(); ++it)
    {
        // A value filled in at run time reads as [herb], not {herb}.
        std::string words = stepWords(*it);
        for (size_t at = words.find('{'); at != std::string::npos; at = words.find('{', at + 1))
        {
            const size_t close = words.find('}', at);
            if (close == std::string::npos) break;
            const std::string inner = words.substr(at + 1, close - at - 1);
            if (!isRef(inner)) continue;
            std::string shown = trim(inner);
            std::replace(shown.begin(), shown.end(), '.', ' ');   // [found count], not [found.count]
            words.replace(at, close - at + 1, "[" + shown + "]");
        }
        out += llformat("%d. ", ++n) + words + "\n";
    }
    return trim(out);
}

// ---- the questions: what the steps do, as the viewer reads them -------------------

namespace
{
    // The questions before a skill is trusted, tried or saved are the one
    // moment the person reviews it: while it runs, no step asks. They showed
    // the card's own summary and each step's `about` -- words its author
    // chose, a stranger or a model talked into it by a notecard -- and never
    // the step itself (the review, 2026-10-06). These read the fields the
    // runner acts on.

    /** {herb} as [herb], and [herb, from step 2] when an earlier step gives it. */
    std::string withPlaceholders(const std::string& s, const std::map<std::string, S32>& from_step)
    {
        std::string words = s;
        for (size_t at = words.find('{'); at != std::string::npos; at = words.find('{', at + 1))
        {
            const size_t close = words.find('}', at);
            if (close == std::string::npos) break;
            const std::string inner = words.substr(at + 1, close - at - 1);
            if (!isRef(inner)) continue;
            std::string name = trim(inner);
            const std::map<std::string, S32>::const_iterator f = from_step.find(name.substr(0, name.find('.')));
            std::replace(name.begin(), name.end(), '.', ' ');
            words.replace(at, close - at + 1, "[" + name +
                          (f != from_step.end() ? llformat(", from step %d", f->second) : std::string()) + "]");
        }
        return words;
    }

    /** A value as a question shows it: text quoted and short; a value filled in at run time as [it]. */
    std::string valueWords(const LLSD& v, const std::map<std::string, S32>& from_step, size_t count = 80)
    {
        if (v.isMap())
        {
            if (v.has("name")) return valueWords(v["name"], from_step, count);
            return v.has("item_id") ? std::string("an item given by its id") : std::string("(several values)");
        }
        const std::string s = trim(v.asString());
        if (matchesAnything(s)) return "anything";   // not a bare "*" to puzzle over
        const bool whole = s.size() > 2 && s.front() == '{' && s.back() == '}'
                        && s.find('{', 1) == std::string::npos && isRef(s.substr(1, s.size() - 2));
        const std::string words = cutChars(withPlaceholders(s, from_step), count);
        return whole ? words : "\"" + words + "\"";
    }

    /** Which object a step means: worn, nearby by name and whose, or an earlier step's. */
    std::string objectWords(const LLSD& o, const std::map<std::string, S32>& from_step)
    {
        if (o.isMap() && o.has("worn"))
            return valueWords(o["worn"], from_step) + ", which you wear";
        if (o.isMap() && o.has("near"))
            return valueWords(o["near"], from_step) + " nearby" +
                   (lower(o["owner"].asString()) == "me" ? " (one of yours)" : " (anybody's)");
        if (o.isMap() && (o.has("object_id") || o.has("id")))
            return "the object " + valueWords(o.has("object_id") ? o["object_id"] : o["id"], from_step);
        return valueWords(o, from_step);
    }

    /** One step, from the fields the runner acts on -- never its `about`. */
    std::string stepForQuestion(const LLSD& step, const std::map<std::string, S32>& from_step)
    {
        const std::string what = step["do"].asString();
        if (what == "lookup")
            return "Look up " + valueWords(step["key"], from_step) + " in the card's "
                 + valueWords(step["table"], from_step) + " list.";
        if (what == "find_item")
        {
            std::string out = "Find " + valueWords(step["name"], from_step);
            if (step.has("folder")) out += " in a folder called " + valueWords(step["folder"], from_step);
            const LLSD places = step.has("in") ? step["in"] : LLSD("inventory");
            std::string where;
            for (S32 i = 0; i < (places.isArray() ? (S32)places.size() : 1); ++i)
            {
                const LLSD& p = places.isArray() ? places[i] : places;
                where += (where.empty() ? "" : " or ")
                       + ((p.isString() && lower(p.asString()) == "inventory")
                          ? std::string("your inventory") : "inside " + objectWords(p, from_step));
            }
            return out + ", looking in " + where + ".";
        }
        if (what == "touch")
        {
            const LLSD& o = step["object"];
            std::string out = (o.isMap() && o.has("worn") ? "Press a button on " : "Click ") + objectWords(o, from_step);
            if (step.has("link") && step.has("face"))
                out += llformat(" (part %d, face %d)", step["link"].asInteger(), step["face"].asInteger());
            else if (step.has("link"))
                out += llformat(" (part %d)", step["link"].asInteger());
            return out + ".";
        }
        if (what == "dialog")
            return "When a menu saying " + valueWords(step["text"], from_step) + " comes up, press "
                 + valueWords(step["press"], from_step) + ".";
        if (what == "rez")
            return "Rez " + valueWords(step["item"], from_step) + " from your inventory"
                 + (step.has("near") ? " next to " + objectWords(step["near"], from_step) : std::string()) + ".";
        if (what == "wait_for_object")
            return "Wait for " + valueWords(step["name"], from_step) + " to appear nearby"
                 + (lower(step["owner"].asString()) == "me" ? " (one of yours)." : ".");
        if (what == "take")
            return lower(step["how"].asString()) == "touch"
                 ? "Click " + objectWords(step["object"], from_step) + " to be given it."
                 : "Take " + objectWords(step["object"], from_step) + " into your inventory.";
        if (what == "verify")
            return "Check that " + valueWords(step["item"], from_step) + " came into your inventory.";
        if (what == "accept_offer")
        {
            // Whose offer, in words: a giver named "*,*" read as gibberish in
            // "Make a cure", whose herb boxes are named after their herbs, four
            // different ones for each cure (2026-10-07).
            const std::string owner = trim(step["owner"].asString());
            const bool owned = !owner.empty() && lower(owner) != "anyone";
            const LLSD& from = step["from"].isMap() && !step["from"].has("name") ? step["from"]["near"]
                                                                                 : step["from"];
            const std::string giver = !from.isMap() && matchesAnything(from.asString())
                ? (!owned ? std::string("any object or person")
                   : lower(owner) == "me" ? std::string("one of your own objects")
                                          : "an object owned by " + cutChars(owner, 60))
                : valueWords(from, from_step)
                  + (!owned ? std::string() : lower(owner) == "me" ? std::string(" (one of yours)")
                                                                  : " (owned by " + cutChars(owner, 60) + ")");
            return "Accept what " + giver + " offers you"
                 + (step.has("item") ? " (" + valueWords(step["item"], from_step) + ")" : std::string())
                 + ", pressing Keep.";
        }
        if (what == "sit")
            return "Sit on " + objectWords(step["object"], from_step) + ".";
        if (what == "stand")
            return "Stand up.";
        if (what == "clear_away")
            return step.has("object")
                 ? "Put " + objectWords(step["object"], from_step) + " -- which it rezzed -- in the Trash, if it is still out."
                 : std::string("Put everything it rezzed, and is still out, in the Trash.");
        if (what == "web_call")
        {
            const std::string host = lower(LLURI(trim(step["url"].asString())).hostName());
            std::string out = host.empty()
                ? "Call the web address " + valueWords(step["url"], from_step, 160)
                : "Call the web site " + cutChars(withPlaceholders(host, from_step), 80) + " at "
                  + valueWords(step["url"], from_step, 160);
            if (step["query"].isMap() && step["query"].size() > 0)
            {
                out += ", adding";
                S32 i = 0;
                for (LLSD::map_const_iterator it = step["query"].beginMap(); it != step["query"].endMap(); ++it, ++i)
                {
                    if (i == 4)
                    {
                        out += llformat(" and %d more", (S32)step["query"].size() - 4);
                        break;
                    }
                    out += (i ? ", " : " ") + cutChars(it->first, 30) + " = " + valueWords(it->second, from_step, 40);
                }
            }
            if (!trim(step["key"].asString()).empty())
                out += ", with your key \"" + cutChars(trim(step["key"].asString()), 40) + "\" in the address";
            return out + ".";
        }
        if (what == "say")
            return "Write in the Assistant window: " + valueWords(step["text"], from_step, 160) + ".";
        return "Do " + valueWords(step["do"], from_step) + ".";
    }
}

// static
std::string LumenAISkills::stepsText(const Skill& skill)
{
    // Every step, as the viewer reads it. It goes into the Assistant, beside
    // the question, where there is room; the question itself says what the
    // skill touches (the author, 2026-10-07, at 17 steps shown twice: "this
    // gets too long").
    const size_t STEPS_LONGEST = 6000;
    const S32 count = (S32)skill.steps.size();
    std::string out;
    size_t chars = 0;
    std::map<std::string, S32> from_step;
    for (S32 i = 0; i < count; ++i)
    {
        const LLSD& step = skill.steps[i];
        const std::string line = llformat("%d. ", i + 1) + stepForQuestion(step, from_step);
        const size_t length = charCount(line);
        if (i > 0 && chars + length > STEPS_LONGEST)
        {
            out += count - i == 1 ? std::string("... and 1 more step\n")
                                  : llformat("... and %d more steps\n", count - i);
            break;
        }
        out += line + "\n";
        chars += length;
        if (step.has("as")) from_step[trim(step["as"].asString())] = i + 1;
    }
    return trim(out);
}

std::string LumenAISkills::questionText(const Skill& skill)
{
    // What the skill touches, a line for each kind of thing, read from the
    // fields the runner acts on -- never a step's `about` or the card's own
    // summary, words its writer chose (the review, 2026-10-06). Finding,
    // looking up, waiting and checking change nothing, so they are not listed;
    // the full reading of every step is stepsText.
    static const std::map<std::string, S32> none;   // [herb], not [herb, from step 7]
    static const std::string ACCEPTED = "\x01";     // an item an accept_offer step kept
    auto shown = [](const LLSD& v)
    {
        // "[cure potion]*" reads as "[cure potion]": the pattern is in the steps.
        std::string w = valueWords(v, none);
        const bool quoted = w.size() > 2 && w.front() == '"' && w.back() == '"';
        if (quoted) w = w.substr(1, w.size() - 2);
        while (w.size() > 1 && w.back() == '*') w.pop_back();
        const bool placeholder = w.size() > 2 && w.front() == '[' && w.back() == ']'
                              && w.find('[', 1) == std::string::npos;
        return quoted && !placeholder ? "\"" + w + "\"" : w;
    };
    auto join = [](const std::vector<std::string>& parts)
    {
        std::string out;
        for (size_t i = 0; i < parts.size(); ++i)
            out += (i == 0 ? "" : i + 1 == parts.size() ? " and " : ", ") + parts[i];
        return out;
    };
    auto add = [](std::vector<std::string>& to, const std::string& w)
    {
        if (std::find(to.begin(), to.end(), w) == to.end()) to.push_back(w);
    };

    std::map<std::string, std::string> label;   // what a step's "as" names, in words
    auto thing = [&](const LLSD& o)
    {
        if (!o.isMap())
        {
            const std::string s = trim(o.asString());
            if (s.size() > 2 && s.front() == '{' && s.back() == '}')
            {
                const std::map<std::string, std::string>::const_iterator l = label.find(trim(s.substr(1, s.size() - 2)));
                if (l != label.end() && l->second != ACCEPTED) return l->second;
                if (l != label.end()) return std::string("an item it accepted");
            }
            return shown(o);
        }
        if (o.has("worn")) return shown(o["worn"]) + ", which you wear";
        if (o.has("near")) return shown(o["near"]);
        return objectWords(o, none);
    };

    std::vector<std::string> rezzed, clicked, presses, sits, taken, webs, lines, cleared;
    bool clears_all = false;
    std::map<std::string, S32> accepts;   // from whom -> how many
    S32 rezzed_accepted = 0, menus = 0;
    for (LLSD::array_const_iterator it = skill.steps.beginArray(); it != skill.steps.endArray(); ++it)
    {
        const LLSD& step = *it;
        const std::string what = step["do"].asString();
        const std::string as = trim(step["as"].asString());
        if (what == "find_item" || what == "wait_for_object")
        {
            if (!as.empty()) label[as] = shown(step["name"]);
        }
        else if (what == "rez")
        {
            const std::string w = thing(step["item"]);
            if (w == "an item it accepted") ++rezzed_accepted;
            else add(rezzed, w);
            if (!as.empty())
            {
                const std::string ref = trim(step["item"].asString());
                const std::string inner = ref.size() > 2 && ref.front() == '{' ? trim(ref.substr(1, ref.size() - 2)) : std::string();
                label[as] = label.count(inner) ? label[inner] : w;
            }
        }
        else if (what == "accept_offer")
        {
            const LLSD from = step["from"].isMap() && !step["from"].has("name") ? step["from"]["near"] : step["from"];
            const std::string owner = trim(step["owner"].asString());
            const bool owned = !owner.empty() && lower(owner) != "anyone";
            const std::string whom = !from.isMap() && matchesAnything(from.asString())
                ? (owned ? ownerWords(owner) : std::string("anyone"))
                : shown(from) + (owned ? " (" + ownerWords(owner) + ")" : std::string());
            ++accepts[whom];
            if (!as.empty()) label[as] = ACCEPTED;
        }
        else if (what == "touch") add(clicked, thing(step["object"]));
        else if (what == "dialog")
        {
            ++menus;
            add(presses, shown(step["press"]));
        }
        else if (what == "sit") add(sits, thing(step["object"]));
        else if (what == "clear_away")
        {
            if (step.has("object")) add(cleared, thing(step["object"]));
            else clears_all = true;
        }
        else if (what == "take")
        {
            if (lower(step["how"].asString()) == "touch") add(clicked, thing(step["object"]));
            else add(taken, thing(step["object"]));
        }
        else if (what == "web_call")
        {
            const std::string host = lower(LLURI(trim(step["url"].asString())).hostName());
            add(webs, (host.empty() ? shown(step["url"]) : cutChars(withPlaceholders(host, none), 80))
                    + (trim(step["key"].asString()).empty() ? std::string()
                       : " (with your key \"" + cutChars(trim(step["key"].asString()), 40) + "\")"));
        }
    }

    if (!rezzed.empty() || rezzed_accepted)
    {
        std::vector<std::string> all = rezzed;
        if (rezzed_accepted == 1) all.push_back("an item it accepts");
        else if (rezzed_accepted > 1) all.push_back(llformat("%d items it accepts", rezzed_accepted));
        lines.push_back("Rezzes from your inventory: " + join(all) + ".");
    }
    for (const auto& a : accepts)
        lines.push_back(a.first == "anyone"
            ? (a.second == 1 ? std::string("Accepts anything anybody offers.")
                             : llformat("Accepts %d things anybody offers.", a.second))
            : (a.second == 1 ? "Accepts an item offered by " + a.first + "."
                             : llformat("Accepts %d items offered by ", a.second) + a.first + "."));
    if (!clicked.empty() || menus)
    {
        if (presses.size() > 6)
        {
            presses.resize(6);
            presses.push_back("more");
        }
        std::string l;
        if (clicked.empty())
            l = (menus == 1 ? std::string("Answers a menu") : llformat("Answers %d menus", menus))
              + ", pressing " + join(presses);
        else
        {
            l = "Clicks " + join(clicked);
            if (menus)
                l += ", and presses " + join(presses) + (menus == 1 ? " on its menu" : " on their menus");
        }
        lines.push_back(l + ".");
    }
    if (!sits.empty()) lines.push_back("Sits on " + join(sits) + ".");
    if (!taken.empty()) lines.push_back("Takes " + join(taken) + " into your inventory.");
    if (!webs.empty()) lines.push_back("Calls the web: " + join(webs) + ".");
    if (clears_all)
        lines.push_back("Gives and pays nothing. At the end it puts what it rezzed, if still out, in the "
                        "Trash -- nothing else.");
    else if (!cleared.empty())
        lines.push_back("Gives and pays nothing. It puts " + join(cleared) + ", which it rezzed, in the "
                        "Trash -- nothing else.");
    else
        lines.push_back("Gives, pays and deletes nothing.");
    if (!skill.ask_first) lines.push_back("Runs without asking each time.");

    std::string out = skill.steps.size() == 1 ? std::string("What it does, as the viewer reads its one step:\n")
                    : llformat("What it does, as the viewer reads its %d steps:\n", (S32)skill.steps.size());
    for (const std::string& l : lines) out += "- " + cutChars(l, 300) + "\n";
    return trim(out);
}

// ---- to the model ---------------------------------------------------------------

LLSD LumenAISkills::toolDescriptors() const
{
    LLSD tools = LLSD::emptyArray();
    for (const Skill& s : mSkills)
    {
        // A card the user has not looked at is not put in front of the model
        // on every turn, in words its author chose, as one of the user's own
        // (the review, 2026-10-06): skills lists it as waiting instead.
        // Nor does it vanish: every card saved before trust was the viewer's own
        // list, and every card on a second computer, would have dropped out of
        // every tool list with nothing pointing the way back (the review of the
        // fixes, 2026-10-06). It is listed by name alone, in the viewer's words.
        if (needsTrust(s))
        {
            LLSD props = LLSD::emptyMap();
            for (const Input& in : s.inputs)
            {
                LLSD p;
                p["type"] = "string";
                p["description"] = "an input of this skill";
                props[in.name] = p;
            }
            LLSD schema;
            schema["type"] = "object";
            schema["properties"] = props;
            LLSD tool;
            tool["name"] = s.tool;
            tool["description"] = "\"" + cutChars(s.name, 60) + "\" is a skill in the user's skills folder that "
                                  "they have not looked at yet -- on this computer, or not since it changed. "
                                  "Calling it shows them its steps in the viewer and asks once. Use it only "
                                  "when the user asks for this to be done.";
            tool["inputSchema"] = schema;
            tools.append(tool);
            continue;
        }
        std::string d = s.about;
        if (!s.examples.empty())
        {
            d += "\nSaid like: ";
            for (size_t i = 0; i < s.examples.size(); ++i)
                d += (i ? "; " : "") + std::string("\"") + cutChars(s.examples[i], 100) + "\"";
            d += ".";
        }
        d += "\nA skill the user taught Lumen (\"" + s.name + "\"): the viewer carries out its "
             "steps itself, in order, and says how it went. Use it only when the user asks for "
             "this to be DONE -- a question about it (\"what herbs do I have?\") is not a reason "
             "to run it. If an input is missing, ask the user for it rather than guessing.";
        LLSD props = LLSD::emptyMap();
        LLSD required = LLSD::emptyArray();
        for (const Input& in : s.inputs)
        {
            LLSD p;
            p["type"] = "string";
            p["description"] = in.about.empty() ? in.name : cutChars(in.about, 200);
            if (!in.choices.empty())
            {
                LLSD e = LLSD::emptyArray();
                for (const std::string& c : in.choices) e.append(c);
                p["enum"] = e;
            }
            props[in.name] = p;
            if (in.required) required.append(in.name);
        }
        LLSD schema;
        schema["type"] = "object";
        schema["properties"] = props;
        if (required.size() > 0) schema["required"] = required;
        LLSD tool;
        tool["name"] = s.tool;
        tool["description"] = d;
        tool["inputSchema"] = schema;
        tools.append(tool);
    }
    return tools;
}

LLSD LumenAISkills::describe() const
{
    LLSD out;
    LLSD list = LLSD::emptyArray();
    for (const Skill& s : mSkills)
    {
        LLSD one;
        one["tool"] = s.tool;
        one["name"] = s.name;
        one["notecard"] = s.card_name;
        if (!s.problem.empty()) one["card_problem"] = s.problem;
        // Its steps and its author's words only once the user has looked at
        // it and said yes (the review, 2026-10-06).
        if (needsTrust(s))
        {
            one["waiting_for_user"] = true;
            list.append(one);
            continue;
        }
        one["asks_first"] = s.ask_first;
        if (!s.trigger.empty()) one["trigger"] = s.trigger;
        one["summary"] = s.summary;
        one["card"] = s.card;   // to change it: change this and save it again
        list.append(one);
    }
    out["skills"] = list;
    if (mProblems.size() > 0) out["cards_refused"] = mProblems;
    out["loaded"] = mLoaded;
    return out;
}

std::string LumenAISkills::checkInputs(const Skill& skill, const LLSD& inputs) const
{
    for (const Input& in : skill.inputs)
    {
        const std::string v = trim(inputs[in.name].asString());
        if (v.empty())
        {
            if (!in.required) continue;
            std::string ask = "This skill needs `" + in.name + "`" +
                              (in.about.empty() ? std::string() : " (" + in.about + ")") + ".";
            if (!in.choices.empty())
            {
                ask += " It can be: ";
                for (size_t i = 0; i < in.choices.size(); ++i) ask += (i ? ", " : "") + in.choices[i];
                ask += ".";
            }
            return ask + " Ask the user which -- do not guess -- then call it again with it.";
        }
        if (!in.choices.empty())
        {
            bool fits = false;
            for (const std::string& c : in.choices) fits = fits || lower(c) == lower(v);
            if (!fits)
            {
                std::string ask = "\"" + v + "\" is not one this skill knows for `" + in.name + "`. It can be: ";
                for (size_t i = 0; i < in.choices.size(); ++i) ask += (i ? ", " : "") + in.choices[i];
                return ask + ". Ask the user which they mean.";
            }
        }
    }
    return std::string();
}

bool LumenAISkills::needsTrust(const Skill& skill) const
{
    // Not by who the notecard names as its creator (the review, 2026-10-06):
    // a card a model wrote in the user's own inventory names the user, and
    // editing a shared card is widely held to keep its creator. What counts
    // is this very version: written by save_skill on this computer after the
    // user saw what it does, or looked at and allowed once. Any other card is
    // asked about first, whoever made it -- the user's own from before, or
    // from another computer, once.
    const std::string asset = skill.asset_id.asString();
    return skill.asset_id.isNull() || (!mOwn.has(asset) && !mTrusted.has(asset));
}

void LumenAISkills::trust(const Skill& skill)
{
    mTrusted[skill.asset_id.asString()] = true;
    writeTrusted();
}

void LumenAISkills::noteWritten(const LLUUID& asset_id)
{
    if (asset_id.isNull()) return;
    mOwn[asset_id.asString()] = true;
    writeOwn();
}

// ---- the folder and the files beside it ---------------------------------------------

LLUUID LumenAISkills::skillsFolder() const
{
    if (!gInventory.isInventoryUsable()) return LLUUID::null;
    // Asked on every inventory change, so the answer is kept while it holds.
    if (mFolder.notNull())
    {
        const LLViewerInventoryCategory* cat = gInventory.getCategory(mFolder);
        const LLViewerInventoryCategory* up = cat ? gInventory.getCategory(cat->getParentUUID()) : nullptr;
        if (cat && cat->getName() == SKILLS_FOLDER && up && up->getName() == LumenFolders::LUMEN_FOLDER)
            return mFolder;
        mFolder.setNull();
    }
    const LLUUID lumen = gInventory.findCategoryByName(LumenFolders::LUMEN_FOLDER);
    if (lumen.isNull()) return LLUUID::null;
    LLInventoryModel::cat_array_t* cats = nullptr;
    LLInventoryModel::item_array_t* items = nullptr;
    gInventory.getDirectDescendentsOf(lumen, cats, items);
    if (!cats) return LLUUID::null;
    for (const LLPointer<LLViewerInventoryCategory>& c : *cats)
        if (c && c->getName() == SKILLS_FOLDER) return mFolder = c->getUUID();
    // No adopting a folder by its old name, plain "Skills", any more (the
    // review, 2026-10-06): the inventory rules guard the skills folder by its
    // # name only, so a model could make "Skills", put a card in it and move
    // it into #Lumen, and it was renamed #Skills and loaded unasked. It only
    // ever existed on test accounts.
    return LLUUID::null;
}

void LumenAISkills::readLastGood()
{
    mLastGood = LLSD::emptyMap();
    const std::string path = gDirUtilp->getExpandedFilename(LL_PATH_PER_SL_ACCOUNT, LAST_GOOD_FILE);
    llifstream in(path.c_str());
    if (!in.is_open()) return;
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    LLSD v;
    std::string error;
    if (fromJson(text, v, error) && v.isMap()) mLastGood = v;
}

void LumenAISkills::writeLastGood() const
{
    const std::string path = gDirUtilp->getExpandedFilename(LL_PATH_PER_SL_ACCOUNT, LAST_GOOD_FILE);
    llofstream out(path.c_str());
    if (out.is_open()) out << toJson(mLastGood);
}

void LumenAISkills::readTrusted()
{
    mTrusted = LLSD::emptyMap();
    const std::string path = gDirUtilp->getExpandedFilename(LL_PATH_PER_SL_ACCOUNT, TRUSTED_FILE);
    llifstream in(path.c_str());
    if (!in.is_open()) return;
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    LLSD v;
    std::string error;
    if (fromJson(text, v, error) && v.isMap()) mTrusted = v;
}

void LumenAISkills::writeTrusted() const
{
    const std::string path = gDirUtilp->getExpandedFilename(LL_PATH_PER_SL_ACCOUNT, TRUSTED_FILE);
    llofstream out(path.c_str());
    if (out.is_open()) out << toJson(mTrusted);
}

void LumenAISkills::readOwn()
{
    mOwn = LLSD::emptyMap();
    const std::string path = gDirUtilp->getExpandedFilename(LL_PATH_PER_SL_ACCOUNT, OWN_FILE);
    llifstream in(path.c_str());
    if (!in.is_open()) return;
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    LLSD v;
    std::string error;
    if (fromJson(text, v, error) && v.isMap()) mOwn = v;
}

void LumenAISkills::writeOwn() const
{
    const std::string path = gDirUtilp->getExpandedFilename(LL_PATH_PER_SL_ACCOUNT, OWN_FILE);
    llofstream out(path.c_str());
    if (out.is_open()) out << toJson(mOwn);
}

void LumenAISkills::startLoading()
{
    readLastGood();
    readTrusted();
    readOwn();
    watchFolder();
    scheduleReload();
}

void LumenAISkills::watchFolder()
{
    if (mObserver && gInventory.containsObserver(mObserver)) return;
    mObserver = new LumenSkillsObserver();
    gInventory.addObserver(mObserver);
}

void LumenAISkills::scheduleReload()
{
    mReloadWanted = true;
    if (mLoading) return;   // the run in progress reads again when it ends
    mLoading = true;
    LLCoros::instance().launch("LumenAISkillsLoad", []()
    {
        // A moment's grace, so a card being saved is read once, not halfway.
        llcoro::suspendUntilTimeout(2.0f);
        while (LumenAISkills::instanceExists())
        {
            LumenAISkills& self = LumenAISkills::instance();
            if (!self.mReloadWanted) break;
            self.mReloadWanted = false;
            self.loadNow();
        }
        if (LumenAISkills::instanceExists()) LumenAISkills::instance().mLoading = false;
    });
}

/** Runs inside the loading coroutine: may wait for the region. */
void LumenAISkills::loadNow()
{
    // Inventory first; a fresh login may still be filling it.
    for (S32 i = 0; i < 120 && !gInventory.isInventoryUsable(); ++i) llcoro::suspendUntilTimeout(0.5f);
    if (!gInventory.isInventoryUsable() || LLApp::isExiting()) return;

    const LLUUID folder = skillsFolder();
    std::vector<Skill> loaded;
    LLSD problems = LLSD::emptyMap();
    if (folder.notNull())
    {
        if (!gInventory.isCategoryComplete(folder))
        {
            LLInventoryModelBackgroundFetch::instance().start(folder);
            for (S32 i = 0; i < 40 && !gInventory.isCategoryComplete(folder); ++i)
                llcoro::suspendUntilTimeout(0.5f);
        }
        LLInventoryModel::cat_array_t* cats = nullptr;
        LLInventoryModel::item_array_t* items = nullptr;
        gInventory.getDirectDescendentsOf(folder, cats, items);
        std::vector<LLPointer<LLViewerInventoryItem>> cards;
        if (items)
        {
            for (const LLPointer<LLViewerInventoryItem>& it : *items)
                if (it && it->getType() == LLAssetType::AT_NOTECARD && !it->getIsLinkType()) cards.push_back(it);
        }
        for (const LLPointer<LLViewerInventoryItem>& item : cards)
        {
            if (!LumenAISkills::instanceExists() || LLApp::isExiting()) return;
            const std::string key = item->getUUID().asString();
            std::string text;
            std::string why;
            if (item->getAssetUUID().isNull())
            {
                why = "the card is empty";
            }
            else if (mLastGood.has(key) && mLastGood[key]["asset"].asUUID() == item->getAssetUUID())
            {
                text = mLastGood[key]["text"].asString();   // unchanged since it last worked
            }
            else
            {
                // Read the way read_notecard reads any card, waiting for the region.
                LLSD args;
                args["action"] = "read_notecard";
                args["item_id"] = item->getUUID();
                const F64 give_up = LLTimer::getTotalSeconds() + 30.0;
                while (true)
                {
                    std::string error;
                    const LLSD r = callTool("inventory", args, std::string(), error);
                    if (!error.empty()) { why = error; break; }
                    if (r["status"].asString() == "ready") { text = r["text"].asString(); break; }
                    if (LLTimer::getTotalSeconds() > give_up) { why = "its text did not arrive"; break; }
                    llcoro::suspendUntilTimeout(0.5f);
                }
            }

            Skill s;
            std::string error;
            if (why.empty() && parse(text, s, error))
            {
                LLSD good;
                good["asset"] = item->getAssetUUID();
                good["text"] = text;
                mLastGood[key] = good;
            }
            else
            {
                const std::string problem = why.empty() ? error : why;
                problems[item->getName()] = problem;
                LL_WARNS("AISkills") << "skill card \"" << item->getName() << "\" refused: " << problem << LL_ENDL;
                // The last version of this card that worked, if there is one.
                if (!mLastGood.has(key) || !parse(mLastGood[key]["text"].asString(), s, error)) continue;
                s.problem = problem;
            }
            s.item_id = item->getUUID();
            s.asset_id = mLastGood[key]["asset"].asUUID();
            // What the card holds now, for the folder watcher: a card refused
            // for what it says is not read again on every inventory change
            // (the review, 2026-10-06) -- one whose text did not arrive is.
            const bool unread = !why.empty() && item->getAssetUUID().notNull();
            s.card_asset_id = unread ? s.asset_id : item->getAssetUUID();
            s.creator_id = item->getCreatorUUID();
            s.card_name = item->getName();
            // Two cards for one name: the second gets a number, so both stay reachable.
            std::string tool = s.tool;
            for (S32 k = 2; std::any_of(loaded.begin(), loaded.end(),
                                        [&tool](const Skill& o) { return o.tool == tool; }); ++k)
                tool = s.tool + llformat("_%d", k);
            s.tool = tool;
            loaded.push_back(s);
        }
    }
    if (!LumenAISkills::instanceExists()) return;
    // Forget what was kept for cards that are gone.
    LLSD kept = LLSD::emptyMap();
    for (const Skill& s : loaded) kept[s.item_id.asString()] = mLastGood[s.item_id.asString()];
    mLastGood = kept;
    writeLastGood();

    mSkills = loaded;
    mProblems = problems;
    mLoaded = true;
    LL_INFOS("AISkills") << mSkills.size() << " skill(s) ready, " << problems.size()
                         << " card(s) refused" << (folder.isNull() ? " (no #Lumen/#Skills folder)" : "") << LL_ENDL;
}

// ---- writing a card ------------------------------------------------------------

namespace
{
    std::string jsonString(const std::string& s)
    {
        return boost::json::serialize(boost::json::value(boost::json::string(s)));
    }

    /** The keys of a map in the order a person reads them, the rest after. */
    std::vector<std::string> keyOrder(const LLSD& map, const std::vector<std::string>& first,
                                      const std::vector<std::string>& last)
    {
        std::vector<std::string> out;
        for (const std::string& k : first) if (map.has(k)) out.push_back(k);
        for (LLSD::map_const_iterator it = map.beginMap(); it != map.endMap(); ++it)
        {
            if (std::find(first.begin(), first.end(), it->first) == first.end()
                && std::find(last.begin(), last.end(), it->first) == last.end())
                out.push_back(it->first);
        }
        for (const std::string& k : last) if (map.has(k)) out.push_back(k);
        return out;
    }

    bool isFlat(const LLSD& v)
    {
        if (v.isArray())
        {
            for (LLSD::array_const_iterator it = v.beginArray(); it != v.endArray(); ++it)
                if (it->isMap() || it->isArray()) return false;
            return true;
        }
        return !v.isMap();
    }

    void writeJson(const LLSD& v, const std::string& pad, std::string& out, bool is_step = false, bool top = false)
    {
        if (v.isMap())
        {
            const std::vector<std::string> keys = top
                ? keyOrder(v, { "name", "about", "examples", "trigger", "ask_first", "inputs", "tables", "summary" }, { "steps" })
                : is_step ? keyOrder(v, { "do", "about" }, { "as" })
                          : keyOrder(v, { "name", "about" }, {});
            if (keys.empty()) { out += "{}"; return; }
            // A short map of plain values fits on one line.
            bool one_line = !top && !is_step && keys.size() <= 4;
            for (const std::string& k : keys) one_line = one_line && isFlat(v[k]) && !v[k].isArray();
            if (is_step)
            {
                one_line = true;
                for (const std::string& k : keys) one_line = one_line && (isFlat(v[k]) || (v[k].isMap() && v[k].size() <= 4));
            }
            if (one_line)
            {
                out += "{ ";
                for (size_t i = 0; i < keys.size(); ++i)
                {
                    out += (i ? ", " : "") + jsonString(keys[i]) + ": ";
                    writeJson(v[keys[i]], pad, out);
                }
                out += " }";
                return;
            }
            out += "{\n";
            for (size_t i = 0; i < keys.size(); ++i)
            {
                out += pad + "  " + jsonString(keys[i]) + ": ";
                const bool steps = top && keys[i] == "steps";
                if (steps && v[keys[i]].isArray())
                {
                    out += "[\n";
                    const LLSD& list = v[keys[i]];
                    for (S32 j = 0; j < (S32)list.size(); ++j)
                    {
                        out += pad + "    ";
                        writeJson(list[j], pad + "    ", out, true);
                        out += (j + 1 < (S32)list.size() ? ",\n" : "\n");
                    }
                    out += pad + "  ]";
                }
                else
                {
                    writeJson(v[keys[i]], pad + "  ", out);
                }
                out += (i + 1 < keys.size() ? ",\n" : "\n");
            }
            out += pad + "}";
            return;
        }
        if (v.isArray())
        {
            if (isFlat(v))
            {
                out += "[";
                for (S32 i = 0; i < (S32)v.size(); ++i)
                {
                    out += (i ? ", " : "");
                    writeJson(v[i], pad, out);
                }
                out += "]";
                return;
            }
            out += "[\n";
            for (S32 i = 0; i < (S32)v.size(); ++i)
            {
                out += pad + "  ";
                writeJson(v[i], pad + "  ", out);
                out += (i + 1 < (S32)v.size() ? ",\n" : "\n");
            }
            out += pad + "]";
            return;
        }
        if (v.isBoolean()) { out += v.asBoolean() ? "true" : "false"; return; }
        if (v.isInteger()) { out += llformat("%d", v.asInteger()); return; }
        if (v.isReal())
        {
            const F64 r = v.asReal();
            out += (r == (F64)(S64)r && fabs(r) < 1e9) ? llformat("%lld", (long long)r) : llformat("%g", r);
            return;
        }
        if (v.isUndefined()) { out += "null"; return; }
        out += jsonString(v.asString());
    }
}

// static
std::string LumenAISkills::cardText(const LLSD& card)
{
    std::string out = std::string(CARD_HEADER) + "\n";
    writeJson(card, std::string(), out, false, true);
    return out + "\n";
}

LLUUID LumenAISkills::cardFor(const std::string& name) const
{
    for (const Skill& s : mSkills)
        if (lower(s.name) == lower(trim(name))) return s.item_id;
    return LLUUID::null;
}

// ---- teaching ----------------------------------------------------------------------

namespace
{
    /** The name a person would know a thing by: a worn one by its item, else as the viewer has it. */
    std::string thingName(LLViewerObject* root)
    {
        if (!root) return std::string();
        if (root->isAttachment())
        {
            if (LLViewerInventoryItem* item = gInventory.getItem(root->getAttachmentItemID()))
                return item->getName();
        }
        return LumenAIControl::instanceExists() ? LumenAIControl::instance().objectNameFor(root->getID())
                                                : std::string();
    }

    // What the avatar sits on: the root of its seat, or null (standing, or on the ground).
    LLUUID seatNow()
    {
        if (!isAgentAvatarValid() || !gAgentAvatarp->isSitting()) return LLUUID::null;
        const LLViewerObject* seat = (const LLViewerObject*)gAgentAvatarp->getParent();
        const LLViewerObject* root = seat ? seat->getRootEdit() : nullptr;
        return root ? root->getID() : LLUUID::null;
    }

    // Seated avatars hang off the root too, and are not parts: skipped.
    S32 linkNumber(LLViewerObject* prim)
    {
        LLViewerObject* root = prim ? prim->getRootEdit() : nullptr;
        if (!root || root == prim) return 1;
        S32 n = 2;
        for (const LLViewerObject* child : root->getChildren())
        {
            if (child == prim) return n;
            if (child && !child->isAvatar()) ++n;
        }
        return 1;
    }

    // Requests the endpoint is carrying out right now (LumenAISkills::EndpointActing),
    // by the coroutine each runs on: a request that pauses inside -- a skill's
    // step waiting on the region -- must not make the user's own clicks in the
    // meantime look like the assistant's (the review of the fixes, 2026-10-06).
    std::multiset<std::string> gEndpointActing;
    bool endpointActingHere()
    {
        return !gEndpointActing.empty() && gEndpointActing.count(LLCoros::getName()) > 0;
    }

    // Fifteen minutes is a long routine; a recording forgotten stops by itself.
    const F64 TEACH_LONGEST = 900.0;
    // A long recording is cut, oldest first -- but only what the inventory and
    // the region brought in. Past the ceiling even a click or a menu goes, or a
    // script opening a menu many times a second would grow it without end.
    const S32 TEACH_KEPT = 400;
    const S32 TEACH_CEILING = 1000;
    // More new items than this at once is a folder loading, not something given.
    const S32 TEACH_BURST = 8;
    // An llTextBox arrives as a ScriptDialog whose one button stands for the
    // box the user types into (TEXTBOX_MAGIC_TOKEN, lllslconstants.h).
    const char* const TEXT_BOX_BUTTON = "!!llTextBox!!";

    /**
     * Which part of a linkset, said without the link number: that counts the
     * parts in the order they reached this viewer, which need not be the same
     * next time (the review, 2026-10-06). Its name, its size and where it sits
     * on the root are the same in every session.
     */
    LLSD partOf(LLViewerObject* prim)
    {
        LLSD part;
        const std::string name = LumenAIControl::instanceExists()
            ? LumenAIControl::instance().objectNameFor(prim->getID()) : std::string();
        if (!name.empty()) part["name"] = name;
        const LLVector3 at = prim->getPosition();   // a child's place, in its root's frame
        const LLVector3 size = prim->getScale();
        LLSD offset, scale;
        for (S32 i = 0; i < 3; ++i)
        {
            offset.append(ll_round(at.mV[i], 0.001f));
            scale.append(ll_round(size.mV[i], 0.001f));
        }
        part["offset_from_root"] = offset;
        part["scale"] = scale;
        return part;
    }

    /** The part the user clicked to sit on this seat, when their last click was on it; else null. */
    LLViewerObject* sitClick(LLViewerObject* seat_root)
    {
        if (!seat_root || !LLToolPie::instanceExists()) return nullptr;
        const LLPointer<LLViewerObject> picked = LLToolPie::getInstance()->getPick().getObject();
        LLViewerObject* prim = picked.get();
        if (!prim || prim->isDead() || prim->isAvatar() || prim == seat_root
            || prim->getRootEdit() != seat_root)
            return nullptr;
        return prim;
    }

    /**
     * The number of the event in which this thing of the user's appeared while
     * teaching, or 0. That event is marked, so a long recording keeps it.
     */
    S32 appearedIn(LLSD& events, const LLUUID& id)
    {
        for (S32 i = (S32)events.size() - 1; i >= 0; --i)
        {
            const LLSD& e = events[i];   // read through const: a missing field is not added
            if (e["kind"].asString() != "object_appeared" || e["object_id"].asUUID() != id) continue;
            if (e["owner"].asString() != "you" || !e["rezzed_here"].asBoolean()) return 0;
            const S32 n = e["n"].asInteger();
            events[i]["used_later"] = true;
            return n;
        }
        return 0;
    }

    /**
     * The user picking something up: a thing of theirs that appeared while
     * teaching is gone, and an item of its name -- or its name and more, as a
     * script adds a date -- came into the inventory after it appeared. Nothing
     * else notes a take: the potion the author picked up was missing from the
     * card, and its last check waited for a potion still on the ground
     * (2026-10-06, the main grid). The arrival says so, with the steps to copy.
     */
    void notePickups(LLSD& events)
    {
        for (S32 i = 0; i < (S32)events.size(); ++i)
        {
            const LLSD& arrived = events[i];   // read through const: a missing field is not added
            if (arrived["kind"].asString() != "item_arrived" || arrived.has("picked_up")) continue;
            const std::string item = lower(trim(arrived["name"].asString()));
            if (item.empty()) continue;
            for (S32 j = i - 1; j >= 0; --j)
            {
                const LLSD& a = events[j];
                if (a["kind"].asString() != "object_appeared" || a["owner"].asString() != "you"
                    || a.has("picked_up_in")) continue;
                const std::string thing = lower(trim(a["name"].asString()));
                if (thing.empty()) continue;
                if (item.compare(0, thing.size(), thing) != 0 && thing.compare(0, item.size(), item) != 0) continue;
                LLViewerObject* o = gObjectList.findObject(a["object_id"].asUUID());
                if (o && !o->isDead()) continue;   // still out there: not the one taken
                const S32 n = a["n"].asInteger();
                const std::string as = llformat("picked_%d", n);
                LLSD wait;
                wait["do"] = "wait_for_object";
                wait["about"] = "Wait for " + a["name"].asString();
                wait["name"] = a["name"].asString() + "*";
                wait["owner"] = "me";
                wait["wait"] = 60;
                wait["as"] = as;
                LLSD take;
                take["do"] = "take";
                take["about"] = "Pick up " + a["name"].asString();
                take["object"] = "{" + as + "}";
                LLSD steps = LLSD::emptyArray();
                steps.append(wait);
                steps.append(take);
                events[j]["picked_up_in"] = arrived["n"];
                events[i]["picked_up"] = n;
                events[i]["as_steps"] = steps;
                break;
            }
        }
    }

    /** Names that had not arrived when the thing happened, and the steps copied from them. */
    void fillNames(LLSD& events)
    {
        for (S32 i = 0; i < (S32)events.size(); ++i)
        {
            LLSD& e = events[i];
            if (!e.has("object_id")) continue;
            if (!e.has("name"))
            {
                LLViewerObject* o = gObjectList.findObject(e["object_id"].asUUID());
                const std::string name = o ? thingName(o) : std::string();
                if (!name.empty()) e["name"] = name;
                if (!o && e["kind"].asString() == "object_appeared") e["gone_since"] = true;
            }
            // The step to copy kept the empty name it was made with, and a skill
            // saved from it failed every run with 'nothing called ""'.
            const LLSD& ce = e;
            if (ce.has("name") && ce["as_step"]["object"].isMap() && ce["as_step"]["object"].has("near")
                && ce["as_step"]["object"]["near"].asString().empty())
            {
                const LLSD name = ce["name"];
                e["as_step"]["object"]["near"] = name;
            }
            if (ce.has("prim_id") && ce["part"].isMap() && !ce["part"].has("name")
                && LumenAIControl::instanceExists())
            {
                const std::string part_name = LumenAIControl::instance().objectNameFor(ce["prim_id"].asUUID());
                if (!part_name.empty()) e["part"]["name"] = part_name;
            }
        }
    }
}

LumenAISkills::EndpointActing::EndpointActing()
    : mCoro(LLCoros::getName())
{
    gEndpointActing.insert(mCoro);
}

LumenAISkills::EndpointActing::~EndpointActing()
{
    auto it = gEndpointActing.find(mCoro);
    if (it != gEndpointActing.end()) gEndpointActing.erase(it);
}

void LumenAISkills::noteTeachEvent(LLSD event)
{
    // A number of its own, which the model, the log and the menus share: a
    // place in the list moves when the list is cut, and "pressed" was written
    // onto whatever had moved into the menu's place (the review, 2026-10-06).
    event["n"] = ++mTeachNext;
    event["t"] = ll_round((F32)(LLTimer::getTotalSeconds() - mTeachStarted), 0.1f);
    mTeachEvents.append(event);
    // A routine is minutes, not hours; a recording left on is cut, not grown.
    // What goes first is what the inventory and the region brought in -- never
    // a click, a menu or a sit, which are the routine itself, and cutting the
    // first of them lost the steps a skill begins with.
    while ((S32)mTeachEvents.size() > TEACH_KEPT)
    {
        S32 drop = -1;
        for (S32 i = 0; i < (S32)mTeachEvents.size(); ++i)
        {
            const LLSD& e = mTeachEvents[i];
            const std::string kind = e["kind"].asString();
            if (kind == "item_arrived" || kind == "items_loaded"
                || (kind == "object_appeared" && !e.has("used_later") && !e["rezzed_here"].asBoolean()))
            {
                drop = i;
                break;
            }
        }
        if (drop < 0)
        {
            if ((S32)mTeachEvents.size() <= TEACH_CEILING) break;
            drop = 0;
        }
        mTeachEvents.erase(drop);
        mTeachTruncated = true;
    }
}

void LumenAISkills::noteArrivals()
{
    // Only what really came in. The inventory calls an item "added" whenever
    // this viewer first hears of it, so every outfit link, a folder opened for
    // the first time and the fetch after login all counted as arriving, and
    // pushed the real steps out of the recording (the review, 2026-10-06).
    const LLUUID cof = LLAppearanceMgr::instance().getCOF();
    const LLUUID trash = gInventory.findCategoryUUIDForType(LLFolderType::FT_TRASH);
    const LLUUID library = gInventory.getLibraryRootFolderID();
    // An item made before teaching began was only loaded now. Its creation
    // date is when it reached this inventory -- what the item's "Acquired"
    // and the Recent tab show -- and a server clock a little off is allowed for.
    const time_t began = time_corrected() - (time_t)(LLTimer::getTotalSeconds() - mTeachStarted) - 120;
    std::vector<LLSD> fresh, undated;
    for (const LLUUID& id : gInventory.getAddedIDs())
    {
        LLViewerInventoryItem* item = gInventory.getItem(id);
        if (!item || item->getIsLinkType()) continue;
        if (cof.notNull() && gInventory.isObjectDescendentOf(id, cof)) continue;
        if (trash.notNull() && gInventory.isObjectDescendentOf(id, trash)) continue;
        if (library.notNull() && gInventory.isObjectDescendentOf(id, library)) continue;
        if (item->getCreationDate() != 0 && item->getCreationDate() < began) continue;
        LLSD e;
        e["kind"] = "item_arrived";
        e["item_id"] = id;
        e["name"] = item->getName();
        if (const LLViewerInventoryCategory* c = gInventory.getCategory(item->getParentUUID()))
            e["folder"] = c->getName();
        if (item->getCreationDate() == 0) undated.push_back(e);
        else fresh.push_back(e);
    }
    // An item dated after teaching began really came: a box unpacking nine
    // things is nine arrivals, and was once one bare count (the review of the
    // fixes). Only items with no date may be a folder loading -- many of those
    // at once are one line for all.
    for (const LLSD& e : fresh) noteTeachEvent(e);
    if ((S32)undated.size() > TEACH_BURST)
    {
        LLSD e;
        e["kind"] = "items_loaded";
        e["count"] = (S32)undated.size();
        noteTeachEvent(e);
        return;
    }
    for (const LLSD& e : undated) noteTeachEvent(e);
}

// static
void LumenAISkills::noteTouch(LLViewerObject* object, const LLVector2& st, const LLVector2& uv, S32 face)
{
    // A touch the endpoint sends -- a model's through the touch tool, or a
    // skill's step -- is the assistant's, not the user's (the review, 2026-10-06).
    if (!object || stepRunning() || endpointActingHere() || !LumenAISkills::instanceExists()) return;
    LumenAISkills& self = LumenAISkills::instance();
    if (!self.mTeaching) return;
    self.pollTeaching();   // what came before it, noted first (see the menus)
    if (!self.mTeaching) return;   // that was the end of the fifteenth minute
    LLViewerObject* root = object->getRootEdit();
    LLSD e;
    e["kind"] = "touch";
    e["object_id"] = root->getID();
    e["link"] = linkNumber(object);
    if (object != root)
    {
        e["prim_id"] = object->getID();
        e["part"] = partOf(object);
    }
    e["face"] = face;
    // Both places on the face: across it (llDetectedTouchST) and on its
    // picture (llDetectedTouchUV). They differ when the picture is a sheet of
    // buttons shifted per face, and a HUD reading the second pressed another
    // button when only the first was played back (the author's HUD, 2026-10-06).
    LLSD spot; spot.append(ll_round(st.mV[VX], 0.001f)); spot.append(ll_round(st.mV[VY], 0.001f));
    e["spot"] = spot;
    LLSD uvs; uvs.append(ll_round(uv.mV[VX], 0.001f)); uvs.append(ll_round(uv.mV[VY], 0.001f));
    e["uv"] = uvs;
    S32 parts = 1;
    for (const LLViewerObject* c : root->getChildren()) if (c && !c->isAvatar()) ++parts;
    e["parts"] = parts;
    const std::string name = thingName(root);
    if (!name.empty()) e["name"] = name;

    // The step it becomes, to copy as it is.
    LLSD step;
    step["do"] = "touch";
    LLSD ref;
    S32 appeared = 0;
    // Only the user's own: a tip jar worn by somebody else became a step on the
    // user's outfit, and failed every run with "nothing worn" (the review, 2026-10-06).
    if (root->isAttachment() && isAgentAvatarValid() && root->getAvatarAncestor() == gAgentAvatarp.get())
    {
        // Worn: by the exact name it has in the inventory, which is what is worn.
        std::string worn_name = name;
        if (const LLViewerInventoryItem* item = gInventory.getItem(root->getAttachmentItemID()))
            worn_name = item->getName();
        ref["worn"] = worn_name;
        e["worn_as"] = worn_name;
        if (root->isHUDAttachment()) e["hud"] = true;
        else e["worn"] = true;
        if (LLViewerJointAttachment* at = gAgentAvatarp->getTargetAttachmentPoint(root))
            e["attached_to"] = at->getName();
    }
    else
    {
        if (root->isAttachment()) e["worn_by_someone_else"] = true;
        ref["near"] = name;
        if (root->permYouOwner()) ref["owner"] = "me";
        // Rezzed while it was being taught: the skill must click the one its
        // own run brings out, not the nearest of that name -- yesterday's may
        // still stand closer (the review, 2026-10-06).
        appeared = appearedIn(self.mTeachEvents, root->getID());
    }
    if (appeared > 0)
    {
        e["rezzed_in_this_recording"] = true;
        e["appeared_in"] = appeared;
        step["object"] = llformat("{appeared_%d}", appeared);
    }
    else step["object"] = ref;
    step["link"] = e["link"];
    step["face"] = face;
    step["spot"] = spot;
    step["uv"] = uvs;
    step["parts"] = parts;
    e["as_step"] = step;
    self.noteTeachEvent(e);
}

std::string LumenAISkills::startTeaching()
{
    // A running skill's clicks and menus would be noted as the user's
    // (the review, 2026-10-06).
    if (mRun && mRun->state == Run::RUNNING)
    {
        return "A skill is running right now, and what it does would be noted as the user's. "
               "Wait until it has finished (or the user presses Clear), then call teach_start.";
    }
    mTeaching = true;
    mTeachStarted = LLTimer::getTotalSeconds();
    mTeachStopped = 0.0;
    mTeachEnded.clear();
    mTeachEvents = LLSD::emptyArray();
    mTeachNext = 0;
    mTeachTruncated = false;
    mTeachMenus.clear();
    mTeachMenuPtrs.clear();
    mTeachRoots.clear();
    mTeachSeat = seatNow();
    mTeachLastPos.clear();
    mTeachSettleUntil = 0.0;
    const S32 count = gObjectList.getNumObjects();
    for (S32 i = 0; i < count; ++i)
    {
        LLViewerObject* o = gObjectList.getObject(i);
        if (o && !o->isDead() && o->getRootEdit() == o) mTeachRoots.insert(o->getID());
    }
    watchFolder();   // the same watcher notes what comes into the inventory

    // Menus: as they come up, and which button the user pressed.
    if (LLNotificationChannelPtr visible = LLNotifications::instance().getChannel("Visible"))
    {
        mTeachMenuListener = visible->connectChanged([](const LLSD& payload) -> bool
        {
            if (!LumenAISkills::instanceExists()) return false;
            LumenAISkills& self = LumenAISkills::instance();
            if (!self.mTeaching) return false;
            const std::string sig = payload["sigtype"].asString();
            const LLUUID id = payload["id"].asUUID();
            if (sig == "add")
            {
                LLNotificationPtr n = LLNotifications::instance().find(id);
                if (!n) return false;
                // A script's menu (an llTextBox arrives as one too), its request
                // for permissions, and an item offered -- by somebody's object,
                // by one of the user's own (OwnObjectGiveItem) or by a person.
                // ObjectGiveItem used to be compared on 13 of its 14 letters, so
                // no offer was ever noted (the review, 2026-10-06).
                const std::string kind = n->getName();
                const bool menu = kind.compare(0, 12, "ScriptDialog") == 0;
                const bool permission = kind.compare(0, 14, "ScriptQuestion") == 0;
                const bool offer = kind == "ObjectGiveItem" || kind == "OwnObjectGiveItem"
                                || kind.compare(0, 12, "UserGiveItem") == 0;
                if (!menu && !permission && !offer) return false;
                // In the order it happened. The seat and new objects are looked
                // for twice a second, but a seat's script sends its menu the
                // moment the avatar sits: noted as "menu, then sat on", and a
                // skill written that way waited for a menu that only sitting
                // brings (2026-10-06, the beta grid). Catch up first -- after
                // the filter, so an IM or a group notice costs no look round.
                self.pollTeaching();
                if (!self.mTeaching) return false;   // that was the end of the fifteenth minute
                LLSD e;
                e["kind"] = permission ? "permission_request" : offer ? "item_offered" : "menu";
                e["text"] = n->getMessage();
                const LLSD subs = n->getSubstitutions();
                if (offer)
                {
                    // An offer names its giver as OBJECTFROMNAME and NAME; under
                    // RLV's @shownames, NAME is what the user was shown instead.
                    if (!n->getPayload()["rlv_shownames"].asBoolean() && subs.has("OBJECTFROMNAME"))
                        e["from"] = subs["OBJECTFROMNAME"];
                    else if (subs.has("NAME")) e["from"] = subs["NAME"];
                    if (subs.has("[OBJECTNAME]")) e["item"] = subs["[OBJECTNAME]"];   // sic, brackets and all
                    // Whose object gave it, as object_appeared says it: the
                    // offer's from_id is the object's owner. A giver whose name
                    // changes run to run is then "*" with owner "me" (2026-10-07).
                    if (kind.compare(0, 12, "UserGiveItem") != 0)
                    {
                        const LLUUID owner_id = n->getPayload()["from_id"].asUUID();
                        LLAvatarName av;
                        e["owner"] = owner_id == gAgentID ? std::string("you")
                                   : LLAvatarNameCache::get(owner_id, &av) ? av.getUserName()
                                                                           : std::string("someone else");
                    }
                }
                else if (subs.has("TITLE")) e["from"] = subs["TITLE"];
                else if (subs.has("OBJECTNAME")) e["from"] = subs["OBJECTNAME"];
                LLSD buttons = LLSD::emptyArray();
                if (LLNotificationFormPtr form = n->getForm())
                {
                    for (S32 i = 0; i < form->getNumElements(); ++i)
                    {
                        const LLSD el = form->getElement(i);
                        if (el["type"].asString() != "button") continue;
                        if (el["name"].asString() == TEXT_BOX_BUTTON)
                        {
                            e["text_box"] = true;   // a box to type into, not a button
                            continue;
                        }
                        buttons.append(el.has("text") ? el["text"] : el["name"]);
                    }
                }
                if (buttons.size() > 0) e["buttons"] = buttons;
                self.noteTeachEvent(e);
                self.mTeachMenus[id] = self.mTeachNext;   // by its number: cutting moves its place
                self.mTeachMenuPtrs[id] = n;
            }
            else if (sig == "delete" || sig == "change")
            {
                std::map<LLUUID, S32>::iterator m = self.mTeachMenus.find(id);
                std::map<LLUUID, LLNotificationPtr>::iterator p = self.mTeachMenuPtrs.find(id);
                LLNotificationPtr n = (p != self.mTeachMenuPtrs.end()) ? p->second : LLNotificationPtr();
                // A change counts once it is the answer; a delete ends it either way.
                if (sig == "change" && (!n || !n->isRespondedTo())) return false;
                LLSD* event = nullptr;
                if (m != self.mTeachMenus.end())
                {
                    for (S32 i = (S32)self.mTeachEvents.size() - 1; i >= 0; --i)
                    {
                        if (self.mTeachEvents[i]["n"].asInteger() == m->second)
                        {
                            event = &self.mTeachEvents[i];
                            break;
                        }
                    }
                }
                if (event && n && n->isRespondedTo())
                {
                    const LLSD response = n->getResponse();
                    bool given = false;
                    if (event->has("text_box") && response.has(TEXT_BOX_BUTTON))
                    {
                        // Only that they typed: it can be a PIN or a password.
                        (*event)["typed"] = true;
                        given = true;
                    }
                    else
                    {
                        const std::string chosen = LLNotification::getSelectedOptionName(response);
                        if (!chosen.empty())
                        {
                            // The button as the user saw it: "Ignore", not "Client_Side_Ignore".
                            std::string label = chosen;
                            if (LLNotificationFormPtr form = n->getForm())
                            {
                                const LLSD el = form->getElement(chosen);
                                if (!el["text"].asString().empty()) label = el["text"].asString();
                            }
                            (*event)["pressed"] = label;
                            given = true;
                        }
                    }
                    // Nothing given -- replaced, timed out -- is not an answer.
                    if (given)
                    {
                        (*event)["answered_after"] =
                            ll_round((F32)(LLTimer::getTotalSeconds() - self.mTeachStarted), 0.1f);
                        // Answered by the endpoint (answer_dialogue): the assistant's, not the user's.
                        if (endpointActingHere()) (*event)["answered_by_assistant"] = true;
                    }
                }
                if (m != self.mTeachMenus.end()) self.mTeachMenus.erase(m);
                if (p != self.mTeachMenuPtrs.end()) self.mTeachMenuPtrs.erase(p);
            }
            return false;
        });
    }

    // Objects that come and go, a few times a second.
    LLEventPumps::instance().obtain("mainloop").stopListening("LumenAISkillsTeach");
    LLEventPumps::instance().obtain("mainloop").listen("LumenAISkillsTeach", [](const LLSD&)
    {
        static F64 next = 0.0;
        const F64 now = LLTimer::getTotalSeconds();
        if (now < next) return false;
        next = now + 0.5;
        if (LumenAISkills::instanceExists()) LumenAISkills::instance().pollTeaching();
        return false;
    });
    LL_INFOS("AISkills") << "teaching: watching what the user does" << LL_ENDL;
    // On the screen, not only in the model's reply: that it watches, what, and
    // how to stop it. It began on a model's word alone (the review, 2026-10-06).
    teachNotice(
        "Lumen is watching what you do, to learn it as a skill: your clicks, the menus and the "
        "buttons you press, what appears and what comes into your inventory. Say when you are "
        "done. Clear stops it.");
    return std::string();
}

void LumenAISkills::pollTeaching()
{
    if (!mTeaching) return;
    // Sitting down on something, and standing up: a seat's menu often comes
    // with sitting, and a routine without the sit cannot bring it up.
    const LLUUID seat = seatNow();
    if (seat != mTeachSeat)
    {
        LLSD e, step;
        if (seat.notNull())
        {
            e["kind"] = "sat_on";
            e["object_id"] = seat;
            LLViewerObject* o = gObjectList.findObject(seat);
            const std::string name = o ? thingName(o) : std::string();
            if (!name.empty()) e["name"] = name;
            // The part clicked to sit, when the click is known: on a stool
            // linked to a table the root may seat the avatar somewhere else
            // (the review, 2026-10-06).
            if (LLViewerObject* prim = sitClick(o))
            {
                e["prim_id"] = prim->getID();
                e["link"] = linkNumber(prim);
                e["part"] = partOf(prim);
            }
            step["do"] = "sit";
            // Rezzed while it was being taught: the one the run brings out, as for a touch.
            const S32 appeared = appearedIn(mTeachEvents, seat);
            if (appeared > 0)
            {
                e["rezzed_in_this_recording"] = true;
                e["appeared_in"] = appeared;
                step["object"] = llformat("{appeared_%d}", appeared);
            }
            else
            {
                LLSD ref;
                ref["near"] = name;
                if (o && o->permYouOwner()) ref["owner"] = "me";
                step["object"] = ref;
            }
            e["as_step"] = step;
        }
        else
        {
            e["kind"] = "stood_up";
            step["do"] = "stand";
            e["as_step"] = step;
        }
        mTeachSeat = seat;
        noteTeachEvent(e);
    }
    // Fifteen minutes is a long routine; a recording forgotten is stopped. What
    // was noted is kept, and the next teach_stop says it was cut short.
    if (LLTimer::getTotalSeconds() - mTeachStarted > TEACH_LONGEST)
    {
        endTeaching("time");
        return;
    }
    const LLVector3d me = gAgent.getPositionGlobal();
    // After a teleport or a long jump, everything round about streams in, the
    // user's own house included: none of that was rezzed, and a click on a
    // chair that "appeared" so was written as a click on something the run
    // would rez (the review of the fixes, 2026-10-06).
    const F64 now = LLTimer::getTotalSeconds();
    if (!mTeachLastPos.isExactlyZero() && (me - mTeachLastPos).magVec() > 20.0)
        mTeachSettleUntil = now + 15.0;
    mTeachLastPos = me;
    const S32 count = gObjectList.getNumObjects();
    for (S32 i = 0; i < count; ++i)
    {
        LLViewerObject* o = gObjectList.getObject(i);
        if (!o || o->isDead() || o->getRootEdit() != o || o->isAvatar() || o->isAttachment()) continue;
        if (o->getPCode() != LL_PCODE_VOLUME) continue;
        if (mTeachRoots.count(o->getID())) continue;
        mTeachRoots.insert(o->getID());
        const F32 d = (F32)(o->getPositionGlobal() - me).magVec();
        if (d > 40.f) continue;   // far off is somebody else's business
        LLSD e;
        e["kind"] = "object_appeared";
        e["object_id"] = o->getID();
        e["owner"] = o->permYouOwner() ? "you" : "someone else";
        e["distance"] = ll_round(d, 0.1f);
        // Likely rezzed by the user: theirs, close by, and not in the rush
        // after arriving somewhere. Only such a thing makes a later click or sit
        // a step on what the run itself rezzes.
        if (o->permYouOwner() && d <= 10.f && now >= mTeachSettleUntil) e["rezzed_here"] = true;
        const std::string name = thingName(o);
        if (!name.empty()) e["name"] = name;
        noteTeachEvent(e);
    }
    // A name asked for when the thing appeared comes a moment later: filled in
    // while the thing is still here. Filled in only when teaching stopped, a
    // test cube picked up before that was gone by then, nameless -- and its
    // pick-up could not be matched to it by name (the beta grid, 2026-10-07).
    for (S32 i = 0; i < (S32)mTeachEvents.size(); ++i)
    {
        const LLSD& ce = mTeachEvents[i];   // read through const: a missing field is not added
        if (ce["kind"].asString() != "object_appeared" || ce.has("name")) continue;
        LLViewerObject* o = gObjectList.findObject(ce["object_id"].asUUID());
        if (!o || o->isDead()) continue;
        const std::string name = thingName(o);
        if (!name.empty()) mTeachEvents[i]["name"] = name;
    }
}

/** Stops watching; what was noted stays for teach_stop, unless Clear ended it. */
void LumenAISkills::endTeaching(const std::string& how)
{
    if (!mTeaching) return;
    mTeaching = false;
    mTeachStopped = LLTimer::getTotalSeconds();
    mTeachEnded = how;
    mTeachMenuListener.disconnect();
    LLEventPumps::instance().obtain("mainloop").stopListening("LumenAISkillsTeach");
    mTeachMenus.clear();
    mTeachMenuPtrs.clear();
    // Names, now, while the things are still in view.
    fillNames(mTeachEvents);
    notePickups(mTeachEvents);

    // What was noted, for when a skill made from it fails: kinds and counts in
    // the log; the names and menus' words only for LumenAITest, since a menu
    // can quote what somebody wrote (the review, 2026-10-06).
    const S32 count = (S32)mTeachEvents.size();
    std::map<std::string, S32> kinds;
    for (S32 i = 0; i < count; ++i) ++kinds[mTeachEvents[i]["kind"].asString()];
    std::string counts;
    for (const auto& k : kinds) counts += (counts.empty() ? "" : ", ") + llformat("%d ", k.second) + k.first;
    LL_INFOS("AISkills") << "teaching: stopped" << (how.empty() ? std::string() : " (" + how + ")") << ", "
                         << count << " things noted" << (count > 0 ? ": " + counts : std::string())
                         << (mTeachTruncated ? ", some left out" : "") << LL_ENDL;
    for (S32 i = 0; i < count; ++i)
    {
        const LLSD& e = mTeachEvents[i];
        std::ostringstream line;
        line << "teaching: " << e["n"].asInteger() << ". " << e["kind"].asString();
        if (e.has("name")) line << " \"" << e["name"].asString() << "\"";
        if (e["kind"].asString() == "touch")
            line << " link " << e["link"].asInteger() << " face " << e["face"].asInteger();
        if (e.has("text")) line << " \"" << utf8str_truncate(e["text"].asString(), 60) << "\"";
        if (e.has("pressed")) line << " pressed \"" << e["pressed"].asString() << "\"";
        LL_DEBUGS("LumenAITest") << line.str() << LL_ENDL;
    }

    if (how == "cleared")
    {
        // What was noted goes with the conversation Clear threw away. Clear
        // empties the window right after this, so the line waits a moment
        // and goes into the new conversation.
        mTeachEvents = LLSD::emptyArray();
        LLCoros::instance().launch("LumenAISkillsTeachCleared", []()
        {
            llcoro::suspendUntilTimeout(0.2f);
            teachNotice("Lumen has stopped watching what you do, and forgotten what it saw.");
        });
    }
    else if (how == "time")
    {
        teachNotice(
            llformat("Lumen stopped watching what you do after %d minutes. What it saw until "
                     "then is kept for the assistant.", (S32)(TEACH_LONGEST / 60.0)));
    }
    else
    {
        teachNotice("Lumen has stopped watching what you do.");
    }
}

LLSD LumenAISkills::stopTeaching()
{
    LLSD out;
    if (mTeaching) endTeaching(std::string());
    if (mTeachStarted <= 0.0)
    {
        out["recorded"] = false;   // nothing watched, or handed back already
        return out;
    }
    if (mTeachEnded == "cleared")
    {
        out["recorded"] = false;
        out["cleared"] = true;
    }
    else
    {
        fillNames(mTeachEvents);   // any that arrived since it stopped
        notePickups(mTeachEvents);
        out["recorded"] = true;
        out["seconds"] = ll_round((F32)(mTeachStopped - mTeachStarted), 0.1f);
        if (mTeachEnded == "time")
        {
            // It stopped by itself, and anything the user did after that was not seen.
            out["stopped_early"] = true;
            out["stopped_after_minutes"] = (S32)(TEACH_LONGEST / 60.0);
        }
        if (mTeachTruncated) out["truncated"] = true;
        out["events"] = mTeachEvents;
    }
    // Handed back once: a second teach_stop returned the old recording as if
    // it were new (the review, 2026-10-06).
    mTeachEvents = LLSD::emptyArray();
    mTeachStarted = 0.0;
    mTeachEnded.clear();
    mTeachTruncated = false;
    return out;
}

// ---- running ---------------------------------------------------------------------

namespace
{
    std::string runKey(const std::string& tool, const LLSD& inputs)
    {
        return tool + "|" + toJson(inputs);
    }

    /**
     * A step in the words of this run: "find Mint", not "find {recipe.herbs.0}".
     * Filled in here for the line alone, `about` included; when its `about`
     * names something that has no value, the step's plain words instead.
     */
    std::string stepLine(const LLSD& step, const LLSD& vars)
    {
        std::string unknown;
        const LLSD shown = resolve(step, vars, unknown);
        if (unknown.empty()) return stepWords(shown);
        LLSD bare = step;
        bare.erase("about");
        unknown.clear();
        const LLSD plain = resolve(bare, vars, unknown);
        return stepWords(unknown.empty() ? plain : step);
    }

    /** Ids of every root object in view, so a step can tell what is new. */
    std::set<LLUUID> rootsNow()
    {
        std::set<LLUUID> out;
        const S32 count = gObjectList.getNumObjects();
        for (S32 i = 0; i < count; ++i)
        {
            LLViewerObject* o = gObjectList.getObject(i);
            if (o && !o->isDead() && o->getRootEdit() == o) out.insert(o->getID());
        }
        return out;
    }

    /**
     * The region turning a rez down, in its own words, from a notice that came
     * since `before` -- "Can't rez object ... because the parcel is too full",
     * "... the owner of this land does not allow it", "failed to calculate rez
     * position" -- or "". A rez it refuses used to be waited out for twenty
     * seconds and then put down to "the land may not allow it, or the region
     * is slow" (task 024).
     * Only a notice dated from `sent_utc` on: with more notices waiting than
     * one look lists, `before` cannot hold them all, and an old refusal coming
     * into the list as another is dismissed would have passed for this one's.
     */
    std::string rezRefusal(const std::set<LLUUID>& before, F64 sent_utc)
    {
        std::string error;
        LLSD args; args["action"] = "read_dialogues"; args["limit"] = 50;
        const LLSD r = callTool("viewer", args, std::string(), error);
        for (LLSD::array_const_iterator it = r["dialogues"].beginArray(); it != r["dialogues"].endArray(); ++it)
        {
            const LLUUID id = (*it)["id"].asUUID();
            if (before.count(id)) continue;
            LLNotificationPtr n = LLNotifications::instance().find(id);
            if (!n || n->getDate().secondsSinceEpoch() < sent_utc - 1.0) continue;
            const std::string text = (*it)["text"].asString();
            const std::string t = lower(text);
            // "Failed to place object at specified location" names neither a rez
            // nor a can't, and passed for no refusal at all (Whisper's second
            // herb, 2026-11-26).
            const bool about = t.find("rez") != std::string::npos || t.find("create object") != std::string::npos
                               || t.find("parcel is too full") != std::string::npos
                               || t.find("place object") != std::string::npos;
            const bool refused = t.find("can't") != std::string::npos || t.find("cannot") != std::string::npos
                                 || t.find("can not") != std::string::npos || t.find("unable") != std::string::npos
                                 || t.find("not allow") != std::string::npos || t.find("too full") != std::string::npos
                                 || t.find("failed") != std::string::npos;
            if (about && refused) return utf8str_truncate(trim(text), 200);
        }
        return std::string();
    }

    /**
     * Why a skill cannot be run where the user stands, before it takes or rezzes
     * anything -- or "". A skill that rezzes on land that forbids it, or that
     * is full, used to get as far as fetching the herbs and then stop halfway,
     * with a barrel to clear away (task 024). Only what is certain stops it:
     * the parcel not known yet, or a little room left, is left to the rez,
     * which now says the region's own reason.
     */
    std::string cannotRunHere(const LumenAISkills::Skill& skill)
    {
        S32 rezzes = 0;
        bool clicks = false;
        for (LLSD::array_const_iterator it = skill.steps.beginArray(); it != skill.steps.endArray(); ++it)
        {
            const std::string what = (*it)["do"].asString();
            if (what == "rez") ++rezzes;
            if (what == "touch" || what == "dialog") clicks = true;
        }
        if (rezzes == 0) return std::string();
        LLViewerParcelMgr& pm = LLViewerParcelMgr::instance();
        LLViewerRegion* region = gAgent.getRegion();
        LLParcel* parcel = pm.getAgentParcel();
        if (!region || !parcel) return std::string();
        if (!pm.allowAgentBuild(parcel))
            return "this land does not let you rez things, and the skill rezzes -- nothing was done; "
                   "run it where building is allowed";
        const S32 room = parcel->getSimWideMaxPrimCapacity() - parcel->getSimWidePrimCount();
        if (parcel->getSimWideMaxPrimCapacity() > 0 && room < rezzes)
            return llformat("this land is full (room for %d more), and the skill rezzes %d thing%s -- "
                            "nothing was done", llmax(room, 0), rezzes, rezzes == 1 ? "" : "s");
        // The user's own scripts run on their own land, and on group land that
        // lets group scripts run, whatever the land says about other people's.
        const bool region_off = region->getRegionFlag(REGION_FLAGS_SKIP_SCRIPTS)
                                || region->getRegionFlag(REGION_FLAGS_ESTATE_SKIP_SCRIPTS);
        const bool land_off = !parcel->getAllowOtherScripts() && parcel->getOwnerID() != gAgent.getID()
                              && !(parcel->getAllowGroupScripts() && gAgent.isInGroup(parcel->getGroupID()));
        if (clicks && (region_off || land_off))
            return "scripts are switched off here, so what the skill rezzes would not answer its "
                   "clicks -- nothing was done";
        return std::string();
    }

    std::set<LLUUID> dialoguesNow()
    {
        std::set<LLUUID> out;
        std::string error;
        LLSD args; args["action"] = "read_dialogues"; args["limit"] = 50;
        const LLSD r = callTool("viewer", args, std::string(), error);
        for (LLSD::array_const_iterator it = r["dialogues"].beginArray(); it != r["dialogues"].endArray(); ++it)
            out.insert((*it)["id"].asUUID());
        return out;
    }

    /** Whether something worn outside the inventory still has no name -- asked for now. */
    bool wornNamesComing()
    {
        if (!isAgentAvatarValid()) return false;
        bool coming = false;
        for (const auto& point : gAgentAvatarp->mAttachmentPoints)
        {
            const LLViewerJointAttachment* at = point.second;
            if (!at) continue;
            for (const LLPointer<LLViewerObject>& worn : at->mAttachedObjects)
            {
                LLViewerObject* o = worn.get();
                if (!o || o->isDead() || gInventory.getItem(o->getAttachmentItemID())) continue;
                if (thingName(o).empty()) coming = true;   // thingName asks for it
            }
        }
        return coming;
    }

    /** Something worn, by the name of its item -- a HUD, most often. */
    LLViewerObject* wornByName(const std::string& pattern, std::string& error)
    {
        if (!isAgentAvatarValid()) return nullptr;
        LLInventoryModel::cat_array_t cats;
        LLInventoryModel::item_array_t items;
        gInventory.collectDescendents(LLAppearanceMgr::instance().getCOF(), cats, items, LLInventoryModel::EXCLUDE_TRASH);
        std::vector<std::pair<std::string, LLViewerObject*>> fits;
        const std::string trimmed = trim(pattern);
        const bool wordy = std::any_of(trimmed.begin(), trimmed.end(),
                                       [](unsigned char c) { return std::isalnum(c) || c >= 0x80; });
        for (const LLPointer<LLViewerInventoryItem>& link : items)
        {
            if (!link) continue;
            const LLViewerInventoryItem* item = link->getLinkedItem() ? link->getLinkedItem() : link.get();
            if (!item || item->getType() != LLAssetType::AT_OBJECT) continue;
            LLViewerObject* o = gAgentAvatarp->getWornAttachment(item->getUUID());
            if (!o) continue;
            if (lower(item->getName()) == lower(trim(pattern))) return o;   // its exact name
            // A name with no letter or digit in it -- "." -- is found inside
            // nearly every name: only an exact one counts.
            if (wordy && nameMatches(item->getName(), pattern)) fits.push_back(std::make_pair(item->getName(), o));
        }
        // Worn without being in the inventory at all -- a HUD a script or an
        // experience put on for a while -- is known only by its own name, which
        // is what teaching wrote down (thingName). The author's potion HUD is
        // called "."; a run looked for it among the inventory's names only, and
        // "." fitted five other worn things there (2026-10-06, the main grid).
        for (const auto& point : gAgentAvatarp->mAttachmentPoints)
        {
            const LLViewerJointAttachment* at = point.second;
            if (!at) continue;
            for (const LLPointer<LLViewerObject>& worn : at->mAttachedObjects)
            {
                LLViewerObject* o = worn.get();
                if (!o || o->isDead() || gInventory.getItem(o->getAttachmentItemID())) continue;
                if (lower(thingName(o)) == lower(trim(pattern))) return o;
            }
        }
        if (fits.size() == 1) return fits[0].second;
        if (fits.size() > 1)
        {
            // A body and its HUD from one maker share words; pressing the
            // wrong one is worse than asking.
            std::string names;
            for (size_t i = 0; i < fits.size() && i < 5; ++i) names += (i ? ", \"" : "\"") + fits[i].first + "\"";
            error = "more than one thing worn fits \"" + pattern + "\": " + names +
                    " -- the step must give the exact name of the one to click";
            return nullptr;
        }
        error = "nothing worn is called \"" + pattern + "\" -- is the HUD on?";
        return nullptr;
    }
}

bool LumenAISkills::hasRun(const Skill& skill, const LLSD& inputs) const
{
    return mRun && mRun->key == runKey(skill.tool, inputs)
        && (mRun->state == Run::RUNNING
            || (!mRun->collected && LLTimer::getTotalSeconds() - mRun->finished < RESULT_KEEPS));
}

void LumenAISkills::stopAll()
{
    if (mRun && mRun->state == Run::RUNNING) mRun->stop = true;
    // Teaching too: Clear is the stop people reach for, and what was noted
    // goes with the conversation it was for (the review, 2026-10-06) -- also
    // a recording that stopped by itself and was never handed back.
    if (mTeaching) endTeaching("cleared");
    else if (mTeachStarted > 0.0)
    {
        mTeachEvents = LLSD::emptyArray();
        mTeachEnded = "cleared";
    }
}

namespace
{
    /** An object a step names: an id, something worn, or something nearby by name. */
    LLUUID objectFor(LumenAISkills::Run& run, const LLSD& ref_in, std::string& error,
                     const std::set<LLUUID>* skip = nullptr);

    bool runStep(LumenAISkills::Run& run, const LLSD& step_in, S32 index, std::string& error, bool& may_retry);
}

LLSD LumenAISkills::run(const Skill& skill, const LLSD& inputs)
{
    const std::string key = runKey(skill.tool, inputs);
    const F64 now = LLTimer::getTotalSeconds();

    auto report = [this, &skill]() -> LLSD
    {
        Run& r = *mRun;
        if (r.state != Run::RUNNING) r.collected = true;
        LLSD out;
        out["skill"] = skill.name;
        out["steps"] = (S32)r.skill.steps.size();
        LLSD said = LLSD::emptyArray();
        for (const std::string& s : r.said) said.append(s);
        if (said.size() > 0) out["said"] = said;
        if (r.state == Run::RUNNING)
        {
            out["status"] = "running";
            out["on_step"] = r.step + 1;
            out["doing"] = stepWords(r.skill.steps[r.step]);
            out["settling"] = true;
            out["settle_for"] = 600;
            out["note"] = "The skill is still running; its steps show in the conversation as they "
                          "happen. Call this again with exactly the same arguments to wait for how "
                          "it ends -- it will not start a second time.";
            return out;
        }
        if (r.state == Run::DONE)
        {
            out["status"] = "done";
            out["note"] = "Every step was done and checked. Tell the user in a sentence; the steps "
                          "already showed in the conversation, so do not list them again.";
            return out;
        }
        LLSD e;
        e["code"] = -32000;
        e["message"] = r.not_started
            ? llformat("The skill \"%s\" was not started: %s. Nothing was done. Tell the user "
                       "plainly why.", skill.name.c_str(), r.failure.c_str())
            : r.state == Run::STOPPED
            ? llformat("The skill \"%s\" was stopped at step %d of %d. Nothing after that was done.",
                       skill.name.c_str(), r.step + 1, (S32)r.skill.steps.size())
            : llformat("The skill \"%s\" stopped at step %d of %d (%s): %s. The steps before it "
                       "were done; nothing after it was. Tell the user plainly which step and why. "
                       "Do not try to finish it another way unless they ask.",
                       skill.name.c_str(), r.step + 1, (S32)r.skill.steps.size(),
                       stepWords(r.skill.steps[r.step]).c_str(), r.failure.c_str());
        LLSD w; w["__error"] = e;
        return w;
    };

    if (mRun && mRun->key == key
        && (mRun->state == Run::RUNNING || (!mRun->collected && now - mRun->finished < RESULT_KEEPS)))
    {
        return report();
    }
    if (mRun && mRun->state == Run::RUNNING)
    {
        LLSD e; e["code"] = -32000;
        e["message"] = "Another skill (\"" + mRun->skill.name + "\") is running. Wait for it to "
                       "finish, or the user can stop it with Clear in the Assistant window.";
        LLSD w; w["__error"] = e; return w;
    }
    // While Lumen is watching to learn a skill, a run's clicks and menus would
    // be noted as the user's own (the review, 2026-10-06).
    if (teaching())
    {
        LLSD e; e["code"] = -32000;
        e["message"] = "Lumen is watching what the user does, to learn a new skill, and a skill run "
                       "now would be noted as if they had done it. Finish or stop the teaching "
                       "first, then run it.";
        LLSD w; w["__error"] = e; return w;
    }

    std::shared_ptr<Run> r = std::make_shared<Run>();
    r->key = key;
    r->skill = skill;
    r->inputs = inputs;
    r->started = now;
    r->started_utc = time_corrected();
    r->all_fetched = LLInventoryModelBackgroundFetch::instance().isEverythingFetched();
    r->vars = LLSD::emptyMap();
    for (const Input& in : skill.inputs)
    {
        // The choice as the card spells it, so a table keyed "Fever" is found from "fever".
        std::string v = trim(inputs[in.name].asString());
        for (const std::string& c : in.choices) if (lower(c) == lower(v)) v = c;
        r->vars[in.name] = v;
    }
    {
        const S32 t = today("slt");
        r->vars["today"] = llformat("%04d-%02d-%02d", t / 10000, (t / 100) % 100, t % 100);
    }
    r->roots_before = rootsNow();
    mRun = r;
    {
        std::string list;
        for (LLSD::array_const_iterator it = skill.steps.beginArray(); it != skill.steps.endArray(); ++it)
            list += (list.empty() ? "" : ", ") + (*it)["do"].asString();
        LL_INFOS("AISkills") << "running \"" << skill.name << "\" (" << skill.steps.size() << " steps: "
                             << list << ")" << LL_ENDL;
    }

    auto steps = [r]()
    {
        r->dialogues_before = dialoguesNow();
        const S32 count = (S32)r->skill.steps.size();
        {
            const std::string not_here = cannotRunHere(r->skill);
            if (!not_here.empty())
            {
                r->step = 0;
                r->failure = not_here;
                r->not_started = true;
                r->state = LumenAISkills::Run::FAILED;
                r->finished = LLTimer::getTotalSeconds();
                progress(r->skill.name + ": not started -- " + not_here + ".");
                LL_INFOS("AISkills") << "\"" << r->skill.name << "\" not started: the land here" << LL_ENDL;
                return;
            }
        }
        if (LLViewerRegion* region = gAgent.getRegion()) r->region = region->getHandle();
        progress(r->skill.name + ": starting.");
        bool between = false;   //< stopped before a step began, not during one
        for (r->step = 0; r->step < count; ++r->step)
        {
            if (r->stopped()) { r->state = LumenAISkills::Run::STOPPED; between = true; break; }
            // Somewhere else now -- a teleport, a crossing, a region restart:
            // the rest would rez and click in the wrong place (task 024).
            if (r->moved || r->elsewhere())
            {
                r->failure = "the avatar is no longer in the region it began in -- a teleport or a "
                             "crossing -- and the rest would happen in the wrong place";
                r->state = LumenAISkills::Run::FAILED;
                break;
            }
            const LLSD& step = r->skill.steps[r->step];
            // What the log keeps of a step: never its words (see progress()).
            LL_INFOS("AISkills") << "step " << r->step + 1 << "/" << count << " " << step["do"].asString() << LL_ENDL;
            if (step["do"].asString() != "say")
            {
                progress(llformat("%s: %d/%d -- %s", r->skill.name.c_str(), r->step + 1, count,
                                  stepLine(step, r->vars).c_str()));
            }
            std::string error;
            bool may_retry = false;
            bool ok = runStep(*r, step, r->step, error, may_retry);
            if (!ok && may_retry && !r->stopped() && !r->moved)
            {
                // Once, and only for a wait that ran out -- lag, not a wrong guess.
                // The reason can quote names, inputs and a menu's words: in the
                // log only with LumenAITest debugging on (the review of the fixes).
                LL_INFOS("AISkills") << "step " << r->step + 1 << " failed, trying once more" << LL_ENDL;
                LL_DEBUGS("LumenAITest") << "step " << r->step + 1 << " failed: " << error << LL_ENDL;
                error.clear();
                ok = runStep(*r, step, r->step, error, may_retry);
            }
            if (!ok)
            {
                if (r->moved)
                {
                    r->failure = "the avatar left the region it began in during this step -- a teleport "
                                 "or a crossing -- and the rest would happen in the wrong place";
                    r->state = LumenAISkills::Run::FAILED;
                    break;
                }
                if (r->stopped()) { r->state = LumenAISkills::Run::STOPPED; break; }
                if (step["optional"].asBoolean())
                {
                    progress(r->skill.name + ": skipped, as it may be -- " + error + ".");
                    continue;
                }
                r->failure = step.has("fail") ? step["fail"].asString() + " (" + error + ")" : error;
                r->state = LumenAISkills::Run::FAILED;
                break;
            }
        }
        if (r->state == LumenAISkills::Run::RUNNING)
        {
            r->state = LumenAISkills::Run::DONE;
            r->step = count - 1;
        }
        r->finished = LLTimer::getTotalSeconds();
        if (r->state == LumenAISkills::Run::DONE)
            progress(r->skill.name + ": done.");
        else if (r->state == LumenAISkills::Run::STOPPED)
        {
            // Clear empties the conversation, progress lines and all, so this
            // line alone has to say how far it got.
            if (between && r->step == 0)
                progress(r->skill.name + ": stopped before it began.");
            else if (between)
                progress(llformat("%s: stopped after step %d of %d; nothing after it was done.",
                                  r->skill.name.c_str(), r->step, count));
            else
            {
                const LLSD& step = r->skill.steps[r->step];
                progress(llformat("%s: stopped during step %d of %d (%s); nothing after it was done.",
                                  r->skill.name.c_str(), r->step + 1, count,
                                  stepLine(step, r->vars).c_str()));
            }
        }
        else
            progress(r->skill.name + ": stopped at step " + llformat("%d", r->step + 1) + " -- " + r->failure + ".");
        LL_INFOS("AISkills") << "\"" << r->skill.name << "\" ended "
                             << (r->state == LumenAISkills::Run::DONE ? "done" :
                                 r->state == LumenAISkills::Run::STOPPED ? "stopped" : "failed")
                             << " at step " << r->step + 1 << LL_ENDL;
        if (!r->failure.empty())
            LL_DEBUGS("LumenAITest") << "\"" << r->skill.name << "\" failed: " << r->failure << LL_ENDL;
    };
    LLCoros::instance().launch("LumenAISkillRun", [r, steps]()
    {
        // Not one step inside the skill_run call that started it: every step
        // goes through the front door again, which begins a new request and
        // wiped that call's own state, its `approved` among it (the review,
        // 2026-10-06). The first step waits for the next frame.
        try
        {
            llcoro::suspend();
            steps();
        }
        catch (const LLCoros::Stop&)
        {
            // The viewer is closing; LLCoros ends the coroutine itself.
            if (r->state == LumenAISkills::Run::RUNNING) r->state = LumenAISkills::Run::STOPPED;
            if (r->finished <= 0.0) r->finished = LLTimer::getTotalSeconds();
            throw;
        }
        catch (const std::exception& e)
        {
            // A fault of the viewer's own. Never out of here, where it would be
            // thrown again on the main loop and close the viewer -- a long
            // number in a value did -- and never a run left "running" until a
            // restart (the review, 2026-10-06).
            LL_WARNS("AISkills") << "\"" << r->skill.name << "\" hit a fault at step " << r->step + 1
                                 << ": " << e.what() << LL_ENDL;
            const S32 count = (S32)r->skill.steps.size();
            if (r->step >= count) r->step = count - 1;
            if (r->step < 0) r->step = 0;
            if (r->finished <= 0.0) r->finished = LLTimer::getTotalSeconds();
            if (r->state == LumenAISkills::Run::RUNNING)
            {
                r->state = LumenAISkills::Run::FAILED;
                r->failure = "the viewer ran into a fault of its own while doing it";
                progress(r->skill.name + ": stopped at step " + llformat("%d", r->step + 1) + " -- " + r->failure + ".");
            }
        }
    });
    return report();
}

namespace
{
    /**
     * How much slower than usual things are right now, 1 to 3: every wait is
     * stretched by it. A busy region runs its scripts and physics slower (time
     * dilation under 1), and a slow line delays every menu, offer and object on
     * its way (the ping). A wait sized for a quiet evening ran out in a crowd
     * (task 024, docs/SKILLS-LAG.md).
     */
    F64 lagFactor()
    {
        F64 f = 1.0;
        LLViewerRegion* region = gAgent.getRegion();
        if (!region) return f;
        const F32 dilation = region->getTimeDilation();
        if (dilation > 0.05f && dilation < 0.95f) f /= (F64)dilation;
        if (gMessageSystem)
        {
            if (LLCircuitData* cd = gMessageSystem->mCircuitInfo.findCircuit(region->getHost()))
            {
                const F64 ping = (F64)cd->getPingDelayAveraged().value() / 1000.0;
                if (ping > 0.3) f *= 1.0 + (ping - 0.3);
            }
        }
        // The first minutes after a login: the viewer is still being shown
        // everything around it, and something new can reach it late. Whisper's
        // barrel, a minute after her first login on a new computer, stood in
        // front of her -- the author saw it -- while her viewer had not been
        // shown it within the 46 s the step waited; the run a minute later saw
        // its barrel at once (2026-10-07, her log).
        if (LLStartUp::getStartupState() >= STATE_STARTED && gLoggedInTime.getElapsedTimeF32() < 180.f)
            f = llmax(f, 3.0);
        return llclamp(f, 1.0, 3.0);
    }

    /** Seconds since login, or -1 before it. */
    F64 sinceLogin()
    {
        return LLStartUp::getStartupState() >= STATE_STARTED ? (F64)gLoggedInTime.getElapsedTimeF32() : -1.0;
    }

    F64 waitFor(const LLSD& step, F64 fallback = DEFAULT_WAIT)
    {
        const F64 w = step.has("wait") ? step["wait"].asReal() : fallback;
        return llclamp(w * lagFactor(), 1.0, LONGEST_WAIT);
    }

    std::string stepRequestId(const LumenAISkills::Run& run, S32 index, const char* what)
    {
        return llformat("skill:%s:%.0f:%d:%s", run.skill.tool.c_str(), run.started * 1000.0, index, what);
    }

    /**
     * The item a refused rez handed back, once it is in the inventory again: by
     * its own id (a copyable one never left), or something of its name that
     * arrived since `since`. Null when it has not come back in a while, or the
     * run was stopped (then `error` says so).
     */
    LLUUID itemBack(LumenAISkills::Run& run, const LLUUID& id, const std::string& name, F64 since,
                    std::string& error)
    {
        const F64 until = LLTimer::getTotalSeconds() + 15.0 * lagFactor();
        while (true)
        {
            if (id.notNull() && gInventory.getItem(id)) return id;
            if (!name.empty())
                for (const auto& a : run.arrived)
                    if (a.at >= since && a.name == name && gInventory.getItem(a.id)) return a.id;
            if (LLTimer::getTotalSeconds() > until) return LLUUID::null;
            if (!run.pause(0.5)) { error = "stopped"; return LLUUID::null; }
        }
    }

    /**
     * A step checked again once its values are filled in: empty when it will
     * do, else why not. The card is checked as written, but an optional input
     * left out becomes "", and a field that is only {name} becomes whatever
     * that holds, maps included. A rez of "" made the default plywood box and
     * called it done, an accept_offer from "" kept anything from anyone, and a
     * dialog text of "" matched any window (the review, 2026-10-06).
     */
    std::string filledInProblem(const std::string& what, const LLSD& step)
    {
        // Words: text or a number, with something in it -- never a map, a list or nothing.
        auto words = [](const LLSD& v)
        {
            return !v.isUndefined() && !v.isMap() && !v.isArray() && !trim(v.asString()).empty();
        };
        auto field = [&step](const char* key) -> LLSD
        {
            return step.has(key) ? step[key] : LLSD();
        };
        auto blank = [](const char* key)
        {
            return std::string("its \"") + key + "\" came out empty once the values were filled in "
                   "-- was an input left out?";
        };
        auto wrong = [](const char* key, const char* want)
        {
            return std::string("its \"") + key + "\" is not " + want + " once the values are filled in";
        };

        // Every field a step of its kind must have. Not `as`, which names a
        // result and is never filled in, and not for `say`: a line with
        // nothing in it does no harm.
        if (what != "say")
        {
            if (const BlockRule* rule = blockRule(what))
            {
                for (const char* key : rule->required)
                {
                    if (std::string(key) == "as") continue;
                    const LLSD v = field(key);
                    if (v.isUndefined() || ((v.isMap() || v.isArray()) ? v.size() == 0 : trim(v.asString()).empty()))
                        return blank(key);
                }
            }
        }

        // ...and in the shape the step uses it.
        if (what == "dialog")
        {
            if (!words(field("text"))) return wrong("text", "the words of a menu");
            if (!words(field("press"))) return wrong("press", "the label of a button");
        }
        else if (what == "touch" || what == "sit" || what == "take")
        {
            const LLSD o = field("object");
            bool named = words(o);
            if (o.isMap())
            {
                for (const char* k : { "object_id", "id", "worn", "near" })
                    if (o.has(k) && words(o[k])) named = true;
            }
            if (!named) return wrong("object", "an object");
        }
        else if (what == "rez")
        {
            const LLSD item = field("item");
            if (item.isMap())
            {
                LLUUID id;
                const std::string s = item["item_id"].asString();
                if (!LLUUID::validate(s) || !id.set(s) || id.isNull()) return wrong("item", "an item found in the inventory");
            }
            else if (!words(item)) return wrong("item", "an item");
        }
        else if (what == "accept_offer")
        {
            const LLSD from = field("from");
            if (!(from.isMap() ? (words(from["name"]) || words(from["near"])) : words(from)))
                return wrong("from", "the name of who offers it");
            // "me", "anyone", or whose: a person's account name.
            const LLSD owner_v = field("owner");
            if (owner_v.isDefined() && !words(owner_v))
                return wrong("owner", "\"me\", \"anyone\" or a person's name");
            const std::string owner = lower(trim(owner_v.asString()));
            // Anything from anyone, and what is kept is rezzed or worn a few steps on.
            const LLSD item = field("item");
            if ((owner.empty() || owner == "anyone") && !from.isMap() && matchesAnything(from.asString())
                && (item.isUndefined() || (!item.isMap() && matchesAnything(item.asString()))))
                return "it would keep anything anybody offers -- give it an owner (\"me\" for the "
                       "user's own objects, or the owner's name), or name who offers it or what";
        }
        else if (what == "verify")
        {
            const LLSD item = field("item");
            if (!(item.isMap() ? words(item["name"]) : words(item))) return wrong("item", "the name of an item");
        }
        else if (what == "find_item" || what == "wait_for_object")
        {
            if (!words(field("name"))) return wrong("name", "a name");
        }
        return std::string();
    }

    LLUUID objectFor(LumenAISkills::Run& run, const LLSD& ref_in, std::string& error,
                     const std::set<LLUUID>* skip)
    {
        std::string missing;
        const LLSD ref = resolve(ref_in, run.vars, missing);
        if (!missing.empty()) { error = "nothing has given " + missing + " a value yet"; return LLUUID::null; }

        auto byId = [&error, &run](const std::string& s) -> LLUUID
        {
            LLUUID id;
            if (!LLUUID::validate(s) || !id.set(s) || id.isNull()) { error = "\"" + s + "\" is not an object"; return LLUUID::null; }
            if (!gObjectList.findObject(id))
            {
                error = "that object is not in view any more";
                // Something this run rezzed, taken back by the land: a sandbox's
                // auto-return can clear a barrel away in the middle of a run, and
                // "not in view" did not say why (task 024, the beta grid's notices).
                auto rz = run.rezzed.find(id);
                if (rz != run.rezzed.end() && !rz->second.empty())
                {
                    std::string rerr;
                    LLSD args; args["action"] = "read_dialogues"; args["limit"] = 50;
                    const LLSD r = callTool("viewer", args, std::string(), rerr);
                    const std::string want = lower("'" + rz->second + "' has been returned");
                    for (LLSD::array_const_iterator it = r["dialogues"].beginArray(); it != r["dialogues"].endArray(); ++it)
                    {
                        const std::string t = lower((*it)["text"].asString());
                        if (t.find(want) != std::string::npos || (t.find("returned") != std::string::npos
                            && t.find("auto return") != std::string::npos && t.find(lower(rz->second)) != std::string::npos))
                        {
                            error = "\"" + rz->second + "\" was taken back by the land's auto-return (it is in "
                                    "Lost and Found) -- this land returns things after a while, so the skill "
                                    "is best run where things may stay longer";
                            break;
                        }
                    }
                }
                return LLUUID::null;
            }
            return id;
        };
        if (ref.isString()) return byId(ref.asString());
        if (ref.isMap() && ref.has("object_id")) return byId(ref["object_id"].asString());
        if (ref.isMap() && ref.has("id")) return byId(ref["id"].asString());
        if (ref.isMap() && ref.has("worn"))
        {
            // A HUD worn without an inventory item is known only by its own
            // name, which the region sends when it is asked for: wait a moment
            // for those names rather than answer from the inventory's names
            // alone. The potion HUD "." was looked for straight after a login,
            // before its name had come, and "." fitted five other worn things
            // by their names instead (2026-10-06, the main grid).
            const std::string want = ref["worn"].asString();
            const F64 until = LLTimer::getTotalSeconds() + 6.0;
            while (true)
            {
                std::string err;
                if (LLViewerObject* o = wornByName(want, err)) return o->getID();
                if (!wornNamesComing() || LLTimer::getTotalSeconds() > until)
                {
                    error = err;
                    return LLUUID::null;
                }
                if (!run.pause(0.25)) { error = "stopped"; return LLUUID::null; }
            }
        }
        if (ref.isMap() && ref.has("near"))
        {
            const std::string pattern = ref["near"].asString();
            const bool mine = lower(ref["owner"].asString()) == "me";
            const F32 within = ref.has("within") ? (F32)ref["within"].asReal() : 20.f;
            // What this run rezzed comes first: a skill seldom tidies up after
            // itself, so yesterday's cauldron is often still standing, and it
            // may be the nearer one -- the run rezzed a fresh one and then
            // touched the old (the review, 2026-10-06). By its own name or the
            // item's.
            {
                LLUUID best;
                F32 best_d = 1.e9f;
                for (const auto& rz : run.rezzed)
                {
                    if (skip && skip->count(rz.first)) continue;
                    LLViewerObject* o = gObjectList.findObject(rz.first);
                    if (!o || o->isDead()) continue;
                    const std::string called = thingName(o);
                    if (!nameMatches(rz.second, pattern) && (called.empty() || !nameMatches(called, pattern)))
                        continue;
                    const F32 d = (F32)(o->getPositionGlobal() - gAgent.getPositionGlobal()).magVec();
                    if (d <= within && d < best_d) { best_d = d; best = rz.first; }
                }
                if (best.notNull()) return best;
            }
            for (S32 tries = 0; tries < 8; ++tries)
            {
                LLSD args;
                args["action"] = "look_nearby";
                args["find"] = patternWords(pattern);
                args["radius"] = within;
                const LLSD r = callTool("movement", args, std::string(), error);
                if (!error.empty()) return LLUUID::null;
                LLUUID best;
                F32 best_d = 1.e9f;
                for (LLSD::array_const_iterator it = r["found"].beginArray(); it != r["found"].endArray(); ++it)
                {
                    if (!nameMatches((*it)["name"].asString(), pattern)) continue;
                    std::vector<LLUUID> ids;
                    if ((*it)["object_ids"].isArray())
                        for (LLSD::array_const_iterator i = (*it)["object_ids"].beginArray(); i != (*it)["object_ids"].endArray(); ++i)
                            ids.push_back(i->asUUID());
                    else ids.push_back((*it)["object_id"].asUUID());
                    for (const LLUUID& id : ids)
                    {
                        LLViewerObject* o = gObjectList.findObject(id);
                        if (!o || (mine && !LumenAIControl::isOwnedByMe(o))) continue;
                        if (skip && skip->count(id)) continue;
                        const F32 d = (F32)(o->getPositionGlobal() - gAgent.getPositionGlobal()).magVec();
                        if (d < best_d) { best_d = d; best = id; }
                    }
                }
                if (best.notNull()) return best;
                if (!r["pending"].asBoolean() && tries >= 1) break;   // names were all in, and none fit
                if (!run.pause(1.0)) { error = "stopped"; return LLUUID::null; }
            }
            error = "nothing called \"" + pattern + "\"" + (mine ? " of the user's own" : "") +
                    llformat(" is within %.0f m", within);
            return LLUUID::null;
        }
        error = "the step does not say which object";
        return LLUUID::null;
    }

    struct FoundItem { LLUUID id; std::string name; std::string where; S32 date = 0; };

    class NameCollector : public LLInventoryCollectFunctor
    {
    public:
        NameCollector(const std::string& pattern, const std::string& kind, const std::string& folder)
            : mPattern(pattern), mKind(lower(kind)), mFolder(lower(folder)) {}
        bool operator()(LLInventoryCategory*, LLInventoryItem* item) override
        {
            if (!item) return false;
            const LLViewerInventoryItem* vi = dynamic_cast<const LLViewerInventoryItem*>(item);
            if (vi && vi->getIsLinkType()) return false;   // the item itself, not a link to it
            if (!nameMatches(item->getName(), mPattern)) return false;
            if (!mKind.empty() && lower(LLAssetType::lookup(item->getType())) != mKind) return false;
            if (!mFolder.empty())
            {
                const LLViewerInventoryCategory* parent = gInventory.getCategory(item->getParentUUID());
                bool in = false;
                for (S32 depth = 0; parent && depth < 30 && !in; ++depth)
                {
                    in = lower(parent->getName()).find(mFolder) != std::string::npos;
                    parent = gInventory.getCategory(parent->getParentUUID());
                }
                if (!in) return false;
            }
            return true;
        }
    private:
        std::string mPattern, mKind, mFolder;
    };

    bool findItem(LumenAISkills::Run& run, const LLSD& step, std::string& error)
    {
        const std::string pattern = step["name"].asString();
        const std::string as = trim(step["as"].asString());
        std::vector<FoundItem> found;

        // Where to look, in order: "inventory" and/or objects ("in": [...]).
        LLSD places = step.has("in") ? step["in"] : LLSD("inventory");
        if (!places.isArray()) { LLSD one = LLSD::emptyArray(); one.append(places); places = one; }
        for (LLSD::array_const_iterator p = places.beginArray(); p != places.endArray() && found.empty(); ++p)
        {
            if (p->isString() && lower(p->asString()) == "inventory")
            {
                LLInventoryModel::cat_array_t cats;
                LLInventoryModel::item_array_t items;
                NameCollector want(pattern, step["kind"].asString(), step["folder"].asString());
                gInventory.collectDescendentsIf(gInventory.getRootFolderID(), cats, items,
                                                LLInventoryModel::EXCLUDE_TRASH, want);
                for (const LLPointer<LLViewerInventoryItem>& it : items)
                {
                    if (!it) continue;
                    FoundItem f;
                    f.id = it->getUUID();
                    f.name = it->getName();
                    f.where = "inventory";
                    found.push_back(f);
                }
                continue;
            }
            // Inside an object: what list_contents shows.
            std::string why;
            const LLUUID obj = objectFor(run, *p, why);
            if (obj.isNull()) continue;
            LLSD args;
            args["action"] = "list_contents";
            args["object_id"] = obj;
            for (S32 tries = 0; tries < 20; ++tries)
            {
                std::string cerr;
                const LLSD r = callTool("build", args, std::string(), cerr);
                if (!cerr.empty()) break;
                if (r["pending"].asBoolean() || r["status"].asString() == "loading")
                {
                    if (!run.pause(0.5)) { error = "stopped"; return false; }
                    continue;
                }
                const LLSD& list = r.has("items") ? r["items"] : r["contents"];
                for (LLSD::array_const_iterator it = list.beginArray(); it != list.endArray(); ++it)
                {
                    if (!nameMatches((*it)["name"].asString(), pattern)) continue;
                    FoundItem f;
                    f.id = (*it)["item_id"].asUUID();
                    f.name = (*it)["name"].asString();
                    f.where = obj.asString();
                    found.push_back(f);
                }
                break;
            }
        }

        // A date in each name: drop what has expired, soonest first.
        if (step.has("date"))
        {
            const LLSD& spec = step["date"];
            const std::string keep = lower(spec.has("keep") ? spec["keep"].asString() : std::string("unexpired"));
            const S32 now = today(spec["timezone"].asString());
            S32 expired = 0, undated = 0;
            std::vector<FoundItem> kept;
            for (FoundItem& f : found)
            {
                f.date = dateIn(f.name, spec);
                if (!f.date) { ++undated; continue; }
                if (keep == "unexpired" && f.date < now) { ++expired; continue; }
                kept.push_back(f);
            }
            if (kept.empty() && !found.empty())
            {
                error = llformat("%d found, but %s", (S32)found.size(),
                                 expired && undated ? llformat("%d have expired and %d carry no date", expired, undated).c_str()
                                 : expired ? llformat("all %d have expired", expired).c_str()
                                 : "none carries a date in the form the skill expects");
                return false;
            }
            found = kept;
            const std::string order = lower(step.has("order") ? step["order"].asString() : std::string("soonest"));
            std::stable_sort(found.begin(), found.end(), [&order](const FoundItem& a, const FoundItem& b)
                             { return order == "latest" ? a.date > b.date : a.date < b.date; });
        }
        else if (lower(step["order"].asString()) == "name")
        {
            std::stable_sort(found.begin(), found.end(), [](const FoundItem& a, const FoundItem& b) { return a.name < b.name; });
        }

        if (found.empty())
        {
            error = "nothing called \"" + pattern + "\" was found";
            return false;
        }
        const FoundItem& f = found.front();
        LLSD v;
        v["item_id"] = f.id;
        v["name"] = f.name;
        v["where"] = f.where;
        v["count"] = (S32)found.size();
        if (f.date) v["date"] = llformat("%04d-%02d-%02d", f.date / 10000, (f.date / 100) % 100, f.date % 100);
        run.vars[as] = v;
        return true;
    }

    // ---- the web call ----------------------------------------------------------

    const char* const WEB_FILE = "lumen_skills_web.json";      // addresses the user said yes to
    const char* const SKILL_KEY_STORE = "lumen_skill_key";     // in the protected store, like the AI keys

    LLSD readAccountJson(const char* file)
    {
        const std::string path = gDirUtilp->getExpandedFilename(LL_PATH_PER_SL_ACCOUNT, file);
        llifstream in(path.c_str());
        if (!in.is_open()) return LLSD::emptyMap();
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        LLSD v;
        std::string error;
        return fromJson(text, v, error) && v.isMap() ? v : LLSD::emptyMap();
    }

    void writeAccountJson(const char* file, const LLSD& v)
    {
        const std::string path = gDirUtilp->getExpandedFilename(LL_PATH_PER_SL_ACCOUNT, file);
        llofstream out(path.c_str());
        if (out.is_open()) out << toJson(v);
    }

    /**
     * A key by its name, for this avatar, and the one site it was given for --
     * a key is only ever sent there, so a shared skill naming the same key
     * cannot carry it off to an address of its own. Empty when there is none.
     */
    std::string skillKey(const std::string& name, std::string& for_host)
    {
        for_host.clear();
        if (!gSecAPIHandler) return std::string();
        const LLSD record = gSecAPIHandler->getProtectedData(SKILL_KEY_STORE, gAgent.getID().asString() + ":" + name);
        if (!record.isMap()) return std::string();
        for_host = record["host"].asString();
        return record["key"].asString();
    }

    void saveSkillKey(const std::string& name, const std::string& value, const std::string& host)
    {
        if (!gSecAPIHandler) return;
        LLSD record = LLSD::emptyMap();
        record["key"] = value;
        record["host"] = host;
        gSecAPIHandler->setProtectedData(SKILL_KEY_STORE, gAgent.getID().asString() + ":" + name, record);
        gSecAPIHandler->syncProtectedMap();   // without it the key is gone at exit
        LL_INFOS("AISkills") << "saved the skill key \"" << name << "\"" << LL_ENDL;
    }

    /**
     * A question of the viewer's own, waited for: 0 for the first button, 1
     * for any other, -1 when nobody answered in time or the run was stopped.
     * A remembered answer comes back at once, inside add().
     */
    S32 askAndWait(LumenAISkills::Run& run, const std::string& name, const LLSD& subs,
                   LLSD* response_out, F64 seconds)
    {
        std::shared_ptr<S32> answer = std::make_shared<S32>(-1);
        std::shared_ptr<LLSD> said = std::make_shared<LLSD>();
        LLNotificationPtr n = LLNotificationsUtil::add(name, subs, LLSD(),
            [answer, said](const LLSD& notification, const LLSD& response)
            {
                *answer = LLNotificationsUtil::getSelectedOption(notification, response) == 0 ? 0 : 1;
                *said = response;
            });
        const F64 until = LLTimer::getTotalSeconds() + seconds;
        while (*answer < 0 && LLTimer::getTotalSeconds() < until)
        {
            if (!run.pause(0.25)) break;
        }
        if (*answer < 0 && n) LLNotifications::instance().cancel(n);
        if (response_out) *response_out = *said;
        return *answer;
    }

    /**
     * The card's address with its {values} written in. A value that opens the
     * address IS the address, and is used as it is; every value pasted into
     * one is escaped, so it stays in its own place and cannot add a "?", an
     * "&name=", a "#" or an "@" that sends the call, or the key, somewhere
     * else (the review, 2026-10-06). The same names as resolve(), which has
     * already checked that every one of them has a value.
     */
    std::string fillAddress(const std::string& s, const LLSD& vars)
    {
        std::string res;
        size_t at = 0;
        while (true)
        {
            const size_t open = s.find('{', at);
            if (open == std::string::npos) { res += s.substr(at); break; }
            const size_t close = s.find('}', open);
            if (close == std::string::npos) { res += s.substr(at); break; }
            res += s.substr(at, open - at);
            if (!isRef(s.substr(open + 1, close - open - 1)))
            {
                res += s.substr(open, close - open + 1);
                at = close + 1;
                continue;
            }
            LLSD val;
            if (lookupPath(vars, s.substr(open + 1, close - open - 1), val))
            {
                const std::string text = val.isMap() && val.has("name") ? val["name"].asString() : val.asString();
                res += open == 0 ? text : LLURI::escape(text);
            }
            at = close + 1;
        }
        return res;
    }

    /**
     * The host an address will be called at, in lower case, or empty with the
     * reason in `error`. Lumen reads the host with LLURI and curl reads it its
     * own way, and the two disagree about "#", "@" and "\": in
     * https://evil.example#@good.example/x Lumen saw good.example, approved it
     * and bound the key to it, while curl called evil.example (the review,
     * 2026-10-06). Without those, without spaces or control characters, and
     * with a host of plain letters, digits, dots and hyphens, both read the
     * same host. Never quotes the address: it can carry the key.
     */
    std::string addressHost(const std::string& url, std::string& error)
    {
        if (url.compare(0, 8, "https://") != 0)
        {
            error = "a skill may only call https:// addresses";
            return std::string();
        }
        for (const char c : url)
        {
            const U8 u = (U8)c;
            if (u <= 0x20 || u == 0x7f)
            {
                error = "a skill's web address may not have spaces or control characters in it";
                return std::string();
            }
            if (c == '#' || c == '@' || c == '\\')
            {
                error = std::string("a skill's web address may not have \"") + c + "\" in it";
                return std::string();
            }
        }
        const size_t end = url.find_first_of("/?", 8);
        const std::string authority = url.substr(8, end == std::string::npos ? std::string::npos : end - 8);
        const size_t colon = authority.find(':');
        const std::string name = authority.substr(0, colon);
        const std::string port = colon == std::string::npos ? std::string() : authority.substr(colon + 1);
        const bool name_ok = !name.empty() && std::all_of(name.begin(), name.end(), [](char c)
            { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-'; });
        const bool port_ok = std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; });
        if (!name_ok || !port_ok)
        {
            error = "a skill's web address must name its site in plain letters a-z, digits, dots and hyphens "
                    "(a name in another alphabet in its xn-- form)";
            return std::string();
        }
        const std::string host = lower(LLURI(url).hostName());
        if (host != lower(name))
        {
            error = "the web address could not be read the same way twice, so it was not called";
            return std::string();
        }
        return host;
    }

    // The most of a web answer that is kept.
    const size_t WEB_ANSWER_MOST = 65536;

    /**
     * The answer to a skill's web call, handed back to the run without a word
     * in the log. Second Life's own coroutine helper writes the whole address
     * to the log whenever a call fails -- a 401 from a mistyped key, a 404, a
     * timeout -- and a skill's address carries its key and the card's values
     * in the query (the review, 2026-10-06). So the call is made here, the way
     * that helper makes it, and nothing of the address is kept: {ok, code, raw}.
     */
    class WebCallHandler : public LLCore::HttpHandler
    {
    public:
        WebCallHandler(LLEventStream& reply) : mReply(reply) {}

        void onCompleted(LLCore::HttpHandle, LLCore::HttpResponse* response) override
        {
            const LLCore::HttpStatus status = response->getStatus();
            // The answer to a call already given up, before the library has
            // seen that it was: the helper waits for the next one, and so do we.
            if (status == LLCore::HttpStatus(LLCore::HttpStatus::LLCORE, LLCore::HE_HANDLE_NOT_FOUND))
            {
                return;
            }
            LLSD::Binary bytes;
            LLCore::BufferArray* body = response->getBody();
            if (body && body->size())
            {
                bytes.resize(std::min(body->size(), WEB_ANSWER_MOST));
                bytes.resize(body->read(0, &bytes[0], bytes.size()));
            }
            LLSD answer = LLSD::emptyMap();
            answer["ok"] = (bool)status;
            // LLCore keeps an HTTP code as the status's TYPE; below 100 nothing answered.
            answer["code"] = (S32)status.getType();
            answer["raw"] = bytes;
            mReply.post(answer);
        }

    private:
        LLEventStream& mReply;
    };

    bool webCall(LumenAISkills::Run& run, const LLSD& written, const LLSD& step, const LLSD& as,
                 std::string& error, bool& may_retry)
    {
        // From the card's own words, not from `step`, whose values were pasted
        // in as they are.
        std::string url = trim(fillAddress(trim(written["url"].asString()), run.vars));
        const std::string host = addressHost(url, error);
        if (host.empty())
        {
            return false;
        }

        // The first time an address is used, the user says whether it may be.
        LLSD approved = readAccountJson(WEB_FILE);
        if (!approved[host].asBoolean())
        {
            LLSD subs;
            subs["HOST"] = host;
            subs["NAME"] = "\"" + run.skill.name + "\"";
            const S32 a = askAndWait(run, "LumenAskWebAddress", subs, nullptr, 300.0);
            if (a != 0)
            {
                error = a < 0 ? "nobody answered whether it may use " + host
                              : "the user said no to using " + host;
                return false;
            }
            approved[host] = true;
            writeAccountJson(WEB_FILE, approved);
        }

        // Its key, if it needs one: asked for the first time, then kept on this
        // computer. Never in the card, never in what the model is told, never
        // in the log.
        const std::string key_name = trim(step["key"].asString());
        std::string key;
        std::string key_host;
        if (!key_name.empty())
        {
            key = skillKey(key_name, key_host);
            if (!key.empty() && key_host != host)
            {
                error = "the key \"" + key_name + "\" was given for " + key_host + ", not for " + host +
                        ", so it was not sent there";
                return false;
            }
            if (key.empty())
            {
                LLSD subs;
                subs["KEY"] = key_name;
                subs["HOST"] = host;
                subs["NAME"] = "\"" + run.skill.name + "\"";
                LLSD response;
                const S32 a = askAndWait(run, "LumenSetupSkillKey", subs, &response, 300.0);
                key = trim(response["key"].asString());
                if (a != 0 || key.empty())
                {
                    error = "it needs the key \"" + key_name + "\" for " + host + ", and none was given";
                    return false;
                }
                saveSkillKey(key_name, key, host);
                key_host = host;
            }
        }
        // In the address, where the user could see it -- never in a header.
        const std::string key_as = step.has("key_as") ? step["key_as"].asString() : std::string("query:key");
        if (lower(key_as).compare(0, 6, "query:") != 0 || key_as.size() < 7 || step.has("json")
            || (step.has("method") && lower(step["method"].asString()) != "get"))
        {
            error = "a skill's web call is only what a person could paste into a browser -- a GET, "
                    "everything in the address";
            return false;
        }

        // The address's own values, and the key if it goes there.
        LLSD query = step["query"].isMap() ? step["query"] : LLSD::emptyMap();
        if (!key.empty()) query[key_as.substr(6)] = key;
        for (LLSD::map_const_iterator it = query.beginMap(); it != query.endMap(); ++it)
        {
            url += (url.find('?') == std::string::npos ? "?" : "&") + LLURI::escape(it->first) + "="
                 + LLURI::escape(it->second.asString());
        }
        // The address as it will be called, read again: still the host the
        // user approved, and the one the key was given for.
        std::string final_error;
        const std::string final_host = addressHost(url, final_error);
        if (final_host != host || (!key.empty() && final_host != key_host))
        {
            error = final_error.empty() ? "the web address no longer named " + host + " once its values were "
                                          "added, so it was not called"
                                        : final_error;
            return false;
        }

        LLCore::HttpHeaders::ptr_t headers(new LLCore::HttpHeaders);
        headers->append("User-Agent", "Lumen");
        headers->append("Accept", "application/json, text/plain;q=0.9, */*;q=0.5");
        LLCore::HttpOptions::ptr_t options(new LLCore::HttpOptions);
        options->setTimeout((S32)llclamp(step.has("wait") ? step["wait"].asReal() : 20.0, 1.0, 60.0));
        options->setFollowRedirects(false);   // never on to an address nobody approved
        options->setRetries(0);
        // The certificate must be this host's, not only someone's that is
        // trusted: the viewer leaves the name to curl and curl does not check
        // it by default, and this call can carry the user's key (the review,
        // 2026-10-06).
        options->setSSLVerifyPeer(true);
        options->setSSLVerifyHost(true);

        static const LLCore::HttpRequest::policy_t policy = LLCore::HttpRequest::createPolicyClass();
        LLCore::HttpRequest::ptr_t request(new LLCore::HttpRequest);
        LLEventStream reply("LumenAISkillWeb", true);
        std::shared_ptr<WebCallHandler> handler = std::make_shared<WebCallHandler>(reply);
        const LLCore::HttpHandle handle = request->requestGet(policy, url, options, headers, handler);
        if (handle == LLCORE_HTTP_HANDLE_INVALID)
        {
            error = host + " did not answer";
            may_retry = true;
            return false;
        }
        LLSD answer;
        {
            // The library hands back an answer only when asked: once a frame,
            // as the helper does, for as long as this waits.
            LLTempBoundListener pumping(LLEventPumps::instance().obtain("mainloop").listen(
                LLEventPump::ANONYMOUS, [request](const LLSD&) { request->update(0L); return false; }));
            try
            {
                answer = llcoro::suspendUntilEventOn(reply);
            }
            catch (...)
            {
                // Leaving without an answer (the viewer quitting): let the
                // call go, as the helper does.
                request->requestCancel(handle, handler);
                throw;
            }
        }
        if (run.stopped())
        {
            error = "stopped";
            return false;
        }

        std::string text;
        if (answer["raw"].isBinary())
        {
            const LLSD::Binary& bytes = answer["raw"].asBinary();
            text.assign(bytes.begin(), bytes.end());
        }
        const S32 code = answer["code"].asInteger();
        const bool ok = answer["ok"].asBoolean();
        // The host only: an address can carry a key in its query.
        LL_INFOS("AISkills") << "web call to " << host << " answered "
                             << code << ", " << text.size() << " bytes" << LL_ENDL;
        if (!ok)
        {
            error = code >= 100 ? llformat("%s answered %d", host.c_str(), code) : host + " did not answer";
            may_retry = code < 100 || code >= 500;
            return false;
        }
        LLSD v;
        v["status"] = code;
        LLSD parsed;
        std::string perr;
        if (!text.empty() && fromJson(text, parsed, perr)) v["json"] = parsed;
        v["text"] = utf8str_truncate(text, 2000);   // never in the middle of a letter
        if (as.isDefined()) run.vars[trim(as.asString())] = v;
        return true;
    }

    bool runStep(LumenAISkills::Run& run, const LLSD& step_in, S32 index, std::string& error, bool& may_retry)
    {
        may_retry = false;
        const std::string what = step_in["do"].asString();
        std::string missing;
        // `as` names a result and `about` is words for people; neither is filled in.
        LLSD step = step_in;
        const LLSD as = step_in["as"];
        step.erase("as");
        step.erase("about");   // as parse() leaves it out of its check (the review, 2026-10-06)
        step = resolve(step, run.vars, missing);
        if (as.isDefined()) step["as"] = as;
        if (!missing.empty())
        {
            error = "nothing has given " + missing + " a value";
            return false;
        }

        {
            const std::string shape = filledInProblem(what, step);
            if (!shape.empty())
            {
                error = shape;
                return false;
            }
        }

        if (what == "lookup")
        {
            const LLSD& table = run.skill.tables[step["table"].asString()];
            const std::string key = step["key"].asString();
            for (LLSD::map_const_iterator it = table.beginMap(); it != table.endMap(); ++it)
            {
                if (lower(it->first) == lower(key))
                {
                    run.vars[trim(as.asString())] = it->second;
                    return true;
                }
            }
            error = "\"" + key + "\" is not in the " + step["table"].asString() + " list";
            return false;
        }

        if (what == "find_item")
        {
            return findItem(run, step, error);
        }

        if (what == "touch")
        {
            const LLUUID obj = objectFor(run, step["object"], error);
            if (obj.isNull()) return false;
            LLViewerObject* found = gObjectList.findObject(obj);
            if (found && step.has("parts"))
            {
                // The same thing it was taught on: a worn thing with another
                // number of parts is another thing, whatever it is called.
                S32 parts = 1;
                for (const LLViewerObject* c : found->getRootEdit()->getChildren()) if (c && !c->isAvatar()) ++parts;
                if (parts != step["parts"].asInteger())
                {
                    error = llformat("the one found has %d parts, and the one it was taught on had %d -- "
                                     "it is not the same thing", parts, step["parts"].asInteger());
                    return false;
                }
            }
            // Something this run has just rezzed: its scripts start a moment
            // after it arrives, and a click before that is lost. Clicked at once,
            // the author's herbs barrel never brought its menu; told to wait, it
            // did (2026-10-06, the main grid).
            const auto rz = run.rezzed_at.find(obj);
            if (rz != run.rezzed_at.end())
            {
                const F64 ready = rz->second + 4.0 * lagFactor();
                while (LLTimer::getTotalSeconds() < ready)
                {
                    if (!run.pause(0.25)) { error = "stopped"; return false; }
                }
            }
            LLSD args;
            args["action"] = "touch";
            args["object_id"] = obj;
            if (step.has("link")) args["link"] = step["link"];
            if (step.has("face")) args["face"] = step["face"];
            if (step.has("spot")) args["spot"] = step["spot"];
            if (step.has("uv"))   args["uv"] = step["uv"];
            LL_INFOS("AISkills") << "step " << index + 1 << ": touch " << obj << " link "
                                 << step["link"].asInteger() << " face " << step["face"].asInteger()
                                 << " spot " << step["spot"] << " uv " << step["uv"] << LL_ENDL;
            callTool("movement", args, stepRequestId(run, index, "touch"), error);
            return error.empty();
        }

        if (what == "sit")
        {
            const LLUUID obj = objectFor(run, step["object"], error);
            if (obj.isNull()) return false;
            if (seatNow() == obj) return true;
            if (isAgentAvatarValid() && gAgentAvatarp->isSitting())
            {
                // Somewhere else first: up, then down on this.
                LLSD up; up["action"] = "stand";
                callTool("movement", up, stepRequestId(run, index, "stand"), error);
                if (!error.empty()) return false;
                if (!run.pause(1.0)) { error = "stopped"; return false; }
            }
            LLSD args;
            args["action"] = "sit";
            args["object_id"] = obj;
            callTool("movement", args, stepRequestId(run, index, "sit"), error);
            if (!error.empty()) return false;
            const F64 until = LLTimer::getTotalSeconds() + waitFor(step, 10.0);
            while (LLTimer::getTotalSeconds() < until)
            {
                if (seatNow() == obj) return true;
                if (!run.pause(0.25)) { error = "stopped"; return false; }
            }
            error = "it did not sit down on it -- the seat may be taken, or too far away";
            return false;
        }

        if (what == "stand")
        {
            if (!isAgentAvatarValid() || !gAgentAvatarp->isSitting()) return true;
            LLSD args; args["action"] = "stand";
            callTool("movement", args, stepRequestId(run, index, "stand"), error);
            if (!error.empty()) return false;
            const F64 until = LLTimer::getTotalSeconds() + 5.0;
            while (gAgentAvatarp->isSitting() && LLTimer::getTotalSeconds() < until)
            {
                if (!run.pause(0.25)) { error = "stopped"; return false; }
            }
            return true;
        }

        if (what == "dialog")
        {
            // Words compared with their spacing evened out: a menu's own line
            // breaks are spaces in a card.
            auto evened = [](const std::string& in)
            {
                std::string o;
                bool space = false;
                for (char c : lower(in))
                {
                    if (c == ' ' || c == '\n' || c == '\r' || c == '\t') { space = true; continue; }
                    if (space && !o.empty()) o += ' ';
                    space = false;
                    o += c;
                }
                return o;
            };
            const std::string text = evened(step["text"].asString());
            const std::string press = step["press"].asString();
            if (text.empty() || trim(press).empty())
            {
                // Empty words are found in every window's text.
                error = "the step does not say which menu, or which button";
                return false;
            }
            std::string came_up;   // what did come up, for the reason if none fits
            F64 until = LLTimer::getTotalSeconds() + waitFor(step);
            bool clicked_again = false;
            while (true)
            {
                std::string rerr;
                LLSD args; args["action"] = "read_dialogues"; args["limit"] = 50;
                const LLSD r = callTool("viewer", args, std::string(), rerr);
                for (LLSD::array_const_iterator it = r["dialogues"].beginArray(); it != r["dialogues"].endArray(); ++it)
                {
                    const LLUUID id = (*it)["id"].asUUID();
                    if (run.dialogues_before.count(id) || run.answered.count(id)) continue;
                    // Script menus only, an llTextBox among them. Any other
                    // window could be a group invitation with its fee box
                    // after it, a teleport or a friendship offer (the review,
                    // 2026-10-06) -- and only a script menu's words are quoted
                    // in the reason, never somebody's message.
                    const std::string kind = (*it)["kind"].asString();
                    if (kind != "ScriptDialog" && kind != "ScriptDialogGroup") continue;
                    const std::string t = evened((*it)["text"].asString());
                    if (t.find(text) == std::string::npos)
                    {
                        // Cut whole characters, never half of one.
                        if (came_up.find(utf8str_truncate(t, 40)) == std::string::npos)
                            came_up += (came_up.empty() ? "\"" : "; \"") + utf8str_truncate(t, 80) + "\"";
                        continue;
                    }
                    if ((*it).has("assistant_may_answer") && !(*it)["assistant_may_answer"].asBoolean())
                    {
                        error = "the window that came up is one only the user answers -- " +
                                (*it)["kind"].asString();
                        return false;
                    }
                    // The button by its label, as the person sees it.
                    std::string labels;
                    for (LLSD::array_const_iterator c = (*it)["choices"].beginArray(); c != (*it)["choices"].endArray(); ++c)
                    {
                        const std::string label = (*c)["label"].asString();
                        labels += (labels.empty() ? "" : ", ") + label;
                        if (lower(label) == lower(press) || lower((*c)["name"].asString()) == lower(press))
                        {
                            LLSD a; a["action"] = "answer_dialogue"; a["id"] = id; a["choice"] = (*c)["name"];
                            callTool("viewer", a, stepRequestId(run, index, "answer"), error);
                            run.answered.insert(id);
                            return error.empty();
                        }
                    }
                    error = "the menu came up, but has no \"" + press + "\" -- it offers " + labels;
                    return false;
                }
                if (LLTimer::getTotalSeconds() > until)
                {
                    // No menu at all after a click: in a busy region a click
                    // can be lost on its way, or meet a script still waking.
                    // Clicked once more, as a person would -- once, and only
                    // when nothing came up, so a menu that did come is never
                    // answered twice (task 024). A request id of its own: the
                    // first click's would be taken as already done.
                    const S32 before_i = index - 1;
                    if (!clicked_again && came_up.empty() && before_i >= 0
                        && run.skill.steps[before_i]["do"].asString() == "touch")
                    {
                        clicked_again = true;
                        std::string missing;
                        const LLSD prev = resolve(run.skill.steps[before_i], run.vars, missing);
                        std::string terr;
                        const LLUUID obj = missing.empty() ? objectFor(run, prev["object"], terr) : LLUUID::null;
                        if (obj.notNull())
                        {
                            LLSD a;
                            a["action"] = "touch";
                            a["object_id"] = obj;
                            for (const char* k : { "link", "face", "spot", "uv" })
                                if (prev.has(k)) a[k] = prev[k];
                            LL_INFOS("AISkills") << "step " << index + 1 << ": no menu came, clicking again once" << LL_ENDL;
                            callTool("movement", a, stepRequestId(run, index, "click-again"), terr);
                            if (terr.empty())
                            {
                                until = LLTimer::getTotalSeconds() + waitFor(step);
                                continue;
                            }
                        }
                    }
                    break;
                }
                if (!run.pause(0.5)) { error = "stopped"; return false; }
            }
            // Blaming the click before only when there was one: a menu step
            // after a say read "the click before it probably did not press
            // what it should" (2026-10-07, the beta grid).
            const bool after_click = index > 0 && run.skill.steps[index - 1]["do"].asString() == "touch";
            error = "no menu saying \"" + step["text"].asString() + llformat("\" came up within %.0f seconds", waitFor(step))
                  + (!came_up.empty() ? " -- what came up was " + came_up
                     : !after_click   ? std::string(" -- no menu came up at all")
                     : std::string(" -- no menu came up at all")
                       + (clicked_again ? ", though it was clicked twice," : ",")
                       + " so the click before it probably did not press what it should");
            may_retry = false;   // pressing the HUD again is the step before, not this one
            return false;
        }

        if (what == "rez")
        {
            const LLSD item = step["item"];
            const std::string item_id = item.isMap() ? item["item_id"].asString() : item.asString();
            const std::string item_name = item.isMap() ? item["name"].asString() : std::string();
            if (item.isMap() && item.has("where") && item["where"].asString() != "inventory")
            {
                error = "it is inside an object, and a skill cannot take things out of one yet";
                return false;
            }
            LLSD args;
            args["action"] = "rez";
            if (LLUUID::validate(item_id)) args["item_id"] = item_id;
            else args["item"] = item.asString();
            if (step.has("near"))
            {
                const LLUUID beside = objectFor(run, step["near"], error);
                if (beside.isNull()) return false;
                args["near"] = beside;
            }
            // An item whose details have not come from the server cannot be
            // rezzed yet: asked for, and waited for, rather than failing.
            if (LLUUID::validate(item_id))
            {
                // Looked up by its id every time round, never a pointer kept
                // across a pause: the item can be purged in the meantime, and
                // the next look would read freed memory (the review, 2026-10-06).
                const LLUUID want(item_id);
                auto itemNow = [&want]() -> LLViewerInventoryItem*
                {
                    LLViewerInventoryItem* inv = gInventory.getItem(want);
                    if (inv && inv->getLinkedItem()) inv = inv->getLinkedItem();
                    return inv;
                };
                LLViewerInventoryItem* inv = itemNow();
                if (inv && !inv->isFinished())
                {
                    inv->fetchFromServer();
                    const F64 give_up = LLTimer::getTotalSeconds() + 20.0;
                    while (LLTimer::getTotalSeconds() < give_up)
                    {
                        if (!run.pause(0.5)) { error = "stopped"; return false; }
                        inv = itemNow();
                        if (!inv || inv->isFinished()) break;
                    }
                }
            }
            const std::set<LLUUID> before = rootsNow();

            // What came of it: a new object of the user's own, of that name.
            std::string name = item_name;
            if (name.empty())
                if (LLViewerInventoryItem* inv = gInventory.getItem(LLUUID(item_id))) name = inv->getName();

            // Once more, a little further round, when Second Life says it could
            // not PLACE it -- and only then: the land refusing, or being full,
            // is the same a metre away. Whisper's second herb went beside
            // Mixherbs onto the very spot the first one stood on, and the region
            // answered "Failed to place object at specified location" (her
            // viewer, 2026-11-26). A refused rez hands a no-copy item back, so
            // the second try waits for it to be in the inventory again; a new
            // request id, or the rez would answer that it had already been done.
            for (S32 attempt = 0; attempt < 2; ++attempt)
            {
                const std::set<LLUUID> notes_before = dialoguesNow();
                const F64 sent = LLTimer::getTotalSeconds();
                const F64 sent_utc = LLDate::now().secondsSinceEpoch();   // a notice's own clock
                callTool("build", args, stepRequestId(run, index, attempt ? "rez-again" : "rez"), error);
                if (!error.empty()) return false;
                F64 next_look = sent + 1.0;
                bool again = false;
                const F64 until = sent + waitFor(step, 20.0);
                while (LLTimer::getTotalSeconds() < until)
                {
                    const S32 count = gObjectList.getNumObjects();
                    for (S32 i = 0; i < count; ++i)
                    {
                        LLViewerObject* o = gObjectList.getObject(i);
                        if (!o || o->isDead() || o->getRootEdit() != o || before.count(o->getID())) continue;
                        if (o->isAttachment() || o->isAvatar()) continue;
                        if ((o->getPositionGlobal() - gAgent.getPositionGlobal()).magVec() > 15.0) continue;
                        // The flag, or the region's word (isOwnedByMe asks): a barrel
                        // stood in front of Whisper, and her viewer never had the flag.
                        if (!LumenAIControl::isOwnedByMe(o)) continue;
                        run.roots_before.insert(o->getID());   // ours now, never "new" again
                        run.rezzed[o->getID()] = name;          // ...but what a later step waits for
                        run.rezzed_at[o->getID()] = LLTimer::getTotalSeconds();
                        LLSD v; v["object_id"] = o->getID(); v["name"] = name;
                        if (as.isDefined()) run.vars[trim(as.asString())] = v;
                        return true;
                    }
                    if (LLTimer::getTotalSeconds() >= next_look)
                    {
                        next_look = LLTimer::getTotalSeconds() + 1.0;
                        const std::string refused = rezRefusal(notes_before, sent_utc);
                        if (!refused.empty())
                        {
                            const std::string r = lower(refused);
                            const bool not_placed = r.find("failed to place") != std::string::npos
                                                    || r.find("rez position") != std::string::npos;
                            LLUUID back;
                            if (attempt == 0 && not_placed)
                                back = itemBack(run, LLUUID::validate(item_id) ? LLUUID(item_id) : LLUUID::null,
                                                name, sent, error);
                            if (back.notNull())
                            {
                                args.erase("item");
                                args["item_id"] = back;
                                if (args.has("near")) args["around"] = 60.0;
                                else args["distance"] = 3.5;   // the tool's own is 2 m
                                LL_INFOS("AISkills") << "step " << index + 1 << ": the region could not place it ("
                                                     << utf8str_truncate(refused, 80) << "); once more, elsewhere"
                                                     << LL_ENDL;
                                progress(llformat("%s: %d/%d -- Second Life could not place it there; trying once "
                                                  "more a little further round",
                                                  run.skill.name.c_str(), index + 1, (S32)run.skill.steps.size()));
                                again = true;
                                break;
                            }
                            if (error == "stopped") return false;
                            error = "the region would not rez it -- it said: " + refused
                                  + (attempt > 0 ? " -- the second time too, a little further round"
                                     : not_placed ? " -- and it was not tried again elsewhere, because the item "
                                                    "had not come back into the inventory"
                                                  : std::string());
                            may_retry = false;
                            return false;
                        }
                    }
                    if (!run.pause(0.25)) { error = "stopped"; return false; }
                }
                if (!again) break;
            }
            {
                // What was new near the user and why none was taken -- counts
                // only, no names -- so a miss is never guessed at again.
                S32 fresh = 0, flagged = 0, attached = 0;
                const S32 count = gObjectList.getNumObjects();
                for (S32 i = 0; i < count; ++i)
                {
                    LLViewerObject* o = gObjectList.getObject(i);
                    if (!o || o->isDead() || o->getRootEdit() != o || before.count(o->getID()) || o->isAvatar()) continue;
                    if ((o->getPositionGlobal() - gAgent.getPositionGlobal()).magVec() > 15.0) continue;
                    ++fresh;
                    if (o->permYouOwner()) ++flagged;
                    if (o->isAttachment()) ++attached;
                }
                LL_INFOS("AISkills") << "step " << index + 1 << ": rez not seen -- " << fresh
                                     << " new thing(s) within 15 m, " << flagged << " with the owner flag, "
                                     << attached << " worn; " << llformat("%.0f", sinceLogin()) << " s since login"
                                     << LL_ENDL;
            }
            {
                // It may well be there: the region rezzed it, and this viewer
                // has not been shown it yet. Said so, so nobody runs it again
                // into a second barrel (2026-10-07).
                const F64 since = sinceLogin();
                error = "nothing new of yours could be seen near after rezzing it"
                      + (since >= 0.0 && since < 300.0
                         ? llformat(" -- this viewer logged in %.0f seconds ago and is still catching up on "
                                    "what is around it, so Second Life may well have rezzed it", since)
                         : std::string(" -- the land may not allow it, or the region is slow, or Second Life "
                                       "rezzed it and has not told this viewer yet"))
                      + ". Look before running it again, so there are not two";
            }
            may_retry = false;   // a second rez could leave two
            return false;
        }

        if (what == "wait_for_object")
        {
            const std::string pattern = step["name"].asString();
            // A thing this run rezzed itself has appeared: teaching notes both
            // the rez and the thing appearing, and a skill waiting for a second
            // blanket after rezzing one waited for nothing (2026-10-06, the
            // beta grid). By its own name or the item's, so its punctuation
            // never stands in the way.
            for (const auto& rz : run.rezzed)
            {
                LLViewerObject* o = gObjectList.findObject(rz.first);
                if (!o || o->isDead()) continue;
                const std::string called = thingName(o);
                if (!nameMatches(rz.second, pattern) && (called.empty() || !nameMatches(called, pattern)))
                    continue;
                LLSD v; v["object_id"] = rz.first; v["name"] = called.empty() ? rz.second : called;
                v["distance"] = (F32)(o->getPositionGlobal() - gAgent.getPositionGlobal()).magVec();
                if (as.isDefined()) run.vars[trim(as.asString())] = v;
                return true;
            }
            LLSD ref;
            ref["near"] = pattern;
            ref["owner"] = step.has("owner") ? step["owner"] : LLSD("anyone");
            ref["within"] = step.has("within") ? step["within"] : LLSD(20.0);
            const F64 until = LLTimer::getTotalSeconds() + waitFor(step, 60.0);
            while (LLTimer::getTotalSeconds() < until)
            {
                std::string ferr;
                const LLUUID id = objectFor(run, ref, ferr, &run.roots_before);
                if (id.notNull())
                {
                    // Some scripts rename an object a moment after it is rezzed,
                    // so the name is read again before it counts.
                    const F64 settle = step.has("settle") ? llclamp(step["settle"].asReal(), 0.0, 10.0) : 2.0;
                    if (settle > 0.0)
                    {
                        if (!run.pause(settle)) { error = "stopped"; return false; }
                        LLSD look; look["action"] = "inspect_object"; look["object_id"] = id;
                        std::string ierr;
                        const LLSD seen = callTool("viewer", look, std::string(), ierr);
                        const std::string now_called = seen["name"].asString();
                        if (!now_called.empty() && !nameMatches(now_called, pattern))
                        {
                            run.roots_before.insert(id);   // it was something else after all
                            continue;
                        }
                    }
                    LLSD v; v["object_id"] = id;
                    if (LLViewerObject* o = gObjectList.findObject(id)) v["distance"] =
                        (F32)(o->getPositionGlobal() - gAgent.getPositionGlobal()).magVec();
                    v["name"] = pattern;
                    run.vars[trim(as.asString())] = v;
                    return true;
                }
                if (!run.pause(1.0)) { error = "stopped"; return false; }
            }
            error = "\"" + pattern + llformat("\" did not appear within %.0f seconds", waitFor(step, 60.0));
            may_retry = true;   // waiting longer is safe
            return false;
        }

        if (what == "take")
        {
            const LLUUID obj = objectFor(run, step["object"], error);
            if (obj.isNull()) return false;
            const std::string how = lower(step.has("how") ? step["how"].asString() : std::string("take"));
            if (how == "touch")
            {
                LLSD args; args["action"] = "touch"; args["object_id"] = obj;
                callTool("movement", args, stepRequestId(run, index, "take-touch"), error);
                return error.empty();
            }
            if (how != "take")
            {
                error = "\"" + how + "\" is not a way a skill can take something yet (take or touch)";
                return false;
            }
            LLSD args; args["action"] = "take"; args["object_id"] = obj;
            callTool("build", args, stepRequestId(run, index, "take"), error);
            return error.empty();
        }

        if (what == "clear_away")
        {
            // Only what this run rezzed (run.rezzed), each to the Trash through
            // build / remove -- the viewer's own delete question with its
            // remember box. Already gone is fine: a barrel often clears itself.
            std::vector<LLUUID> targets;
            if (step.has("object"))
            {
                std::string missing;
                const LLSD ref = resolve(step_in["object"], run.vars, missing);
                LLUUID id;
                if (ref.isMap() && ref.has("object_id")) id = ref["object_id"].asUUID();
                else if (ref.isString()) id.set(ref.asString());
                if (id.isNull() || !run.rezzed.count(id))
                {
                    error = "that is not something this run rezzed, and a skill clears away only what it rezzed itself";
                    return false;
                }
                targets.push_back(id);
            }
            else
            {
                for (const auto& rz : run.rezzed) targets.push_back(rz.first);
            }
            S32 cleared = 0, k = 0;
            for (const LLUUID& id : targets)
            {
                ++k;
                LLViewerObject* o = gObjectList.findObject(id);
                if (!o || o->isDead()) continue;   // gone already
                LLSD args; args["action"] = "remove"; args["object_id"] = id;
                callTool("build", args, stepRequestId(run, index, llformat("clear-%d", k).c_str()), error);
                if (!error.empty()) return false;
                ++cleared;
            }
            LL_INFOS("AISkills") << "step " << index + 1 << ": cleared away " << cleared << " of "
                                 << targets.size() << " thing(s) this run rezzed" << LL_ENDL;
            return true;
        }

        if (what == "verify")
        {
            const std::string pattern = step["item"].isMap() ? step["item"]["name"].asString() : step["item"].asString();
            const F64 until = LLTimer::getTotalSeconds() + waitFor(step);
            while (true)
            {
                for (auto a = run.arrived.begin(); a != run.arrived.end(); ++a)
                {
                    if (!a->verified && nameMatches(a->name, pattern))
                    {
                        if (as.isDefined())
                        {
                            LLSD v; v["item_id"] = a->id; v["name"] = a->name;
                            run.vars[trim(as.asString())] = v;
                        }
                        // Used up: a second verify of the same name waits for a
                        // second one (the review, 2026-10-06).
                        a->verified = true;
                        return true;
                    }
                }
                if (LLTimer::getTotalSeconds() > until) break;
                if (!run.pause(0.5)) { error = "stopped"; return false; }
            }
            error = "\"" + pattern + "\" has not come into the inventory";
            may_retry = true;
            return false;
        }

        if (what == "web_call")
        {
            return webCall(run, step_in, step, as, error, may_retry);
        }

        if (what == "accept_offer")
        {
            // An inventory offer from an object or a person: Keep, as the user
            // would press it -- or nothing to press, when the viewer took it by
            // itself and it has simply arrived.
            // Who offers it: a name, or something found earlier ({cauldron}) by its name.
            // Who offers it: a name, something found earlier, or an object
            // reference like a touch's -- {near: "Cauldron"} -- by its name.
            const LLSD from_v = step["from"];
            const std::string from = trim(!from_v.isMap() ? from_v.asString()
                                          : from_v.has("name") ? from_v["name"].asString()
                                                               : from_v["near"].asString());
            const std::string item = step["item"].isMap() ? step["item"]["name"].asString() : step["item"].asString();
            // Owner "me": only an offer from one of the user's own objects, as the
            // offer itself says (its from_id is the object's owner). A herbs
            // barrel's herbs come from boxes named after four herbs, different
            // for every cure, so their name says nothing a card can hold to
            // (2026-10-07).
            // Or owner "Catten Carter": the storage that hands out the herbs is
            // his, and Whisper is the one using it (the author, the same day).
            const std::string owner = trim(step["owner"].asString());
            const bool owned = !owner.empty() && lower(owner) != "anyone";
            // "Anything" -- an item nobody named. It is rezzed or worn a few steps
            // on, so it is only ever an item whose offer this step saw and checked.
            const bool any_item = matchesAnything(item);
            const F64 began = LLTimer::getTotalSeconds();
            const F64 until = began + waitFor(step, 60.0);
            bool kept = false;
            std::string kept_name;   //< the very item kept, for an item nobody named
            bool unseen = false;     //< something arrived with no offer to read
            // What arrived: after Keep, only from then on; with no offer on the
            // screen, anything not yet used since the run began -- with the
            // viewer accepting by itself (auto-accept, a person's offer taken
            // before its window shows), the item can land during an earlier step
            // and there is nothing to press (the review of the fixes, 2026-10-06).
            auto takeArrival = [&](F64 since) -> bool
            {
                if (item.empty()) return false;
                for (auto a = run.arrived.begin(); a != run.arrived.end(); ++a)
                {
                    if (a->offered || a->at < since) continue;
                    // The one kept: by its whole name, or every word of it.
                    if (!kept_name.empty() ? lower(trim(a->name)) != lower(kept_name) && !nameMatches(a->name, kept_name)
                                           : !nameMatches(a->name, item))
                        continue;
                    if (any_item && !kept)
                    {
                        unseen = true;   // who sent it cannot be told
                        continue;
                    }
                    if (as.isDefined())
                    {
                        LLSD v; v["item_id"] = a->id; v["name"] = a->name;
                        run.vars[trim(as.asString())] = v;
                    }
                    a->offered = true;   // used up by this kind of step, as verify does
                    return true;
                }
                return false;
            };
            while (true)
            {
                if (kept && takeArrival(began)) return true;
                bool offer_up = false;
                if (!kept)
                {
                    std::string rerr;
                    LLSD args; args["action"] = "read_dialogues"; args["limit"] = 50;
                    const LLSD r = callTool("viewer", args, std::string(), rerr);
                    for (LLSD::array_const_iterator it = r["dialogues"].beginArray(); it != r["dialogues"].endArray(); ++it)
                    {
                        const LLUUID id = (*it)["id"].asUUID();
                        const std::string kind = (*it)["kind"].asString();
                        if (run.dialogues_before.count(id) || run.answered.count(id)) continue;
                        // An object's offer, one from the user's own object
                        // (a kind of its own, once skipped, so the step waited
                        // out an offer that was on the screen), or a person's
                        // (the review, 2026-10-06).
                        if (kind != "ObjectGiveItem" && kind != "OwnObjectGiveItem"
                            && kind.compare(0, 12, "UserGiveItem") != 0) continue;
                        // Who it is from, as the offer itself has it -- the
                        // object's name, else the person's -- not anywhere in
                        // its text, where any offer mentioning the word did.
                        std::string giver, offered;
                        if (LLNotificationPtr n = LLNotifications::instance().find(id))
                        {
                            // As teaching read it: under RLV's @shownames, the
                            // name the user was shown, so a skill taught then
                            // matches when run (the review of the fixes).
                            const LLSD& subs = n->getSubstitutions();
                            if (!n->getPayload()["rlv_shownames"].asBoolean())
                                giver = subs["OBJECTFROMNAME"].asString();
                            if (giver.empty()) giver = subs["NAME"].asString();
                            // The item's own name (llimprocessing.cpp): an object's
                            // offer has it bare, in quotes; a person's, in an
                            // inventory link's "name=". Matched against the whole
                            // sentence, a pattern like "Barberry*" -- anchored at
                            // its start -- never fitted, and a potion skill waited
                            // out both herbs on the screen (2026-10-06, the main grid).
                            offered = subs["ITEM_SLURL"].asString();
                            if (offered.compare(0, 11, "secondlife:") == 0)
                            {
                                const size_t q = offered.find("name=");
                                offered = q == std::string::npos ? std::string()
                                                                 : LLURI::unescape(offered.substr(q + 5));
                            }
                            offered = trim(offered);
                            while (!offered.empty() && offered.front() == '\'') offered.erase(0, 1);
                            while (!offered.empty() && offered.back() == '\'') offered.pop_back();
                            offered = trim(offered);
                            // Not known yet: left on the screen for the next look round.
                            if (owned && !ownerIs(n->getPayload()["from_id"].asUUID(), owner)) continue;
                        }
                        else if (owned) continue;   // gone already: whose it was cannot be told
                        if (giver.empty() || !nameMatches(giver, from)) continue;
                        const std::string text = (*it)["text"].asString();
                        if (!item.empty() && !nameMatches(offered.empty() ? text : offered, item)) continue;
                        offer_up = true;
                        // The older form of a person's offer says Accept, not Keep.
                        LLSD a; a["action"] = "answer_dialogue"; a["id"] = id;
                        a["choice"] = kind == "UserGiveItemLegacy" ? "Accept" : "Keep";
                        callTool("viewer", a, stepRequestId(run, index, "keep"), error);
                        run.answered.insert(id);
                        if (!error.empty()) return false;
                        kept = true;
                        if (any_item) kept_name = offered;   // that one, not the next to arrive
                        if (item.empty()) return true;   // nothing named to wait for
                        break;
                    }
                    // Nothing to press: it may already be here.
                    if (!kept && !offer_up && takeArrival(run.started)) return true;
                }
                if (LLTimer::getTotalSeconds() > until) break;
                if (!run.pause(0.5)) { error = "stopped"; return false; }
            }
            const std::string whose = matchesAnything(from) ? (owned ? ownerWords(owner) : std::string("anyone"))
                                    : "\"" + from + "\"" + (owned ? " (" + ownerWords(owner) + ")" : std::string());
            error = kept ? "\"" + (kept_name.empty() ? item : kept_name) + "\" was kept but has not come into the inventory"
                  : unseen ? "no offer from " + whose + " came. Something arrived that the viewer took by "
                             "itself, with no offer to read, so who sent it cannot be told -- and a step that "
                             "keeps any item keeps only what it saw offered. Is accepting items automatically "
                             "turned on?"
                           : "no offer from " + whose + " came";
            may_retry = !kept;
            return false;
        }

        if (what == "say")
        {
            const std::string text = trim(step["text"].asString());
            run.said.push_back(text);
            progress(llformat("%s: %d/%d -- %s", run.skill.name.c_str(), index + 1,
                              (S32)run.skill.steps.size(), text.c_str()));
            return true;
        }

        error = "\"" + what + "\" is not something a skill can do";
        return false;
    }
}
