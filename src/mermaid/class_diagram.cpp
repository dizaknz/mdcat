// class_diagram.cpp - Mermaid classDiagram: parse -> layout -> Canvas render.
//
// Supports: class definitions with members/methods, relationships (inheritance,
// composition, aggregation, association, dependency), notes, and direction TB/LR.

#include <algorithm>
#include <map>
#include <queue>
#include <tuple>
#include <vector>

#include "ascii/canvas.h"
#include "ascii/glyphs.h"
#include "mermaid/diagrams.h"
#include "text.h"

namespace mermaid::detail {

using ascii::Align;
using ascii::BoxStyle;
using ascii::Canvas;
using ascii::Glyphs;
using std::get;
using std::map;
using std::max;
using std::min;
using std::pair;
using std::queue;
using std::sort;
using std::string;
using std::tuple;
using std::vector;

// ---- Data structures ---------------------------------------------------------

struct Member {
    char vis = '+';  // '+', '-', '#', '~'
    string sig;
    bool is_static = false;
};

struct ClassDef {
    string name, fullId;
    vector<Member> members;
    vector<string> inherits;  // base classes from "class X : Base" syntax
};

struct Relationship {
    string fromId, toId, label, toCard;
    int fromIdx = -1, toIdx = -1; // resolved indices
    char arrow = ' '; // '<', '>', 'o', '*', 'x'
    char kindChar = '-'; // '--' or '..'
};

struct Note {
    string text, forId;
    int forIdx = -1;
};

// ---- Helpers -----------------------------------------------------------------

static bool isIdCh(unsigned char c) { return isalnum(c) || c == '_' || c == ':'; }

static void skipWs(const string &s, size_t &i) { while (i < s.size() && isspace((unsigned char)s[i])) i++; }

static string parseId(const string &s, size_t &i) {
    skipWs(s, i);
    size_t start = i;
    while (i < s.size() && isIdCh((unsigned char)s[i])) i++;
    return s.substr(start, i - start);
}

static string parseLabel(const string &s, size_t &i) {
    skipWs(s, i);
    if (i < s.size() && s[i] == '"') {
        i++;
        size_t start = i;
        while (i < s.size() && s[i] != '"') i++;
        string label = s.substr(start, i - start);
        if (i < s.size()) i++; // skip closing "
        return label;
    }
    // Unquoted label: read until end of line or relationship chars
    size_t start = i;
    while (i < s.size() && s[i] != '-' && s[i] != '.' && s[i] != '|' && s[i] != ')' && !isspace((unsigned char)s[i]) && s[i] != '\n' && s[i] != '\r')
        i++;
    string label = s.substr(start, i - start);
    return text::sanitize(label);
}

static string parseCardinality(const string &s, size_t &i) {
    skipWs(s, i);
    if (i >= s.size() || !isdigit((unsigned char)s[i])) return "";
    size_t start = i;
    while (i < s.size() && isdigit((unsigned char)s[i])) i++;
    // Optional cardinality suffix: *, 0..1, 1, 0..*, etc.
    if (i < s.size() && s[i] == '*') { i++; }
    return s.substr(start, i - start);
}

// Parse relationship arrow type from the character stream
static char parseRelKind(const string &s, size_t &i) {
    char marker = ' ';
    
    // Scan backward for arrow markers before dashes (e.g., <|--, *--, o--, x--)
    if (i > 0) {
        size_t j = i;
        while (j > 0 && (s[j-1] == '|' || s[j-1] == ' ')) j--;
        if (j > 0 && (s[j-1] == '<' || s[j-1] == '*' || s[j-1] == 'o' || s[j-1] == 'x')) {
            marker = s[j-1];
        }
    }
    
    // Scan forward past dashes/dots to find arrowhead
    while (i < s.size() && (s[i] == '-' || s[i] == '.')) i++;
    if (i < s.size()) {
        if (s[i] == '>') { marker = '>'; i++; }
        else if (s[i] == '|') { /* continuation */ i++; }
        else if (s[i] == ')') { /* open arrow */ i++; }
    }
    
    // Check for markers after the dashes (e.g., --<)
    if (marker == ' ' && i < s.size() && (s[i] == '<' || s[i] == '*' || s[i] == 'o' || s[i] == 'x')) {
        marker = s[i];
    }
    
    return marker;
}

static string visChar(char v) {
    switch (v) {
        case '+': return "+";
        case '-': return "-";
        case '#': return "#";
        case '~': return "~";
        default:  return "+";
    }
}

// Determine heading direction from dx, dy
static ascii::Heading calcHeading(int dx, int dy) {
    if (dx > 0) return ascii::Heading::Right;
    if (dx < 0) return ascii::Heading::Left;
    if (dy > 0) return ascii::Heading::Down;
    return ascii::Heading::Up;
}

// ---- Member/Class parsing ----------------------------------------------------

static bool parseMemberSig(const string &line, Member &m) {
    m.sig = line;
    if (line.empty()) return false;
    char v = line[0];
    if (v == '+' || v == '-' || v == '#' || v == '~') {
        m.vis = v;
        m.sig = line.substr(1);
    } else {
        m.vis = '+'; // default public
    }
    return !m.sig.empty();
}

static void parseClassMembers(const vector<string> &lines, vector<Member> &members) {
    for (auto &raw : lines) {
        string s = text::trim(raw);
        if (s.empty()) continue;
        // Skip visibility-only markers with no content
        if ((s == "+" || s == "-" || s == "#" || s == "~") && s.size() == 1) continue;
        
        // Check for static keyword
        Member m;
        size_t i = 0;
        skipWs(s, i);
        if (i + 6 <= s.size() && s.substr(i, 6) == "static") {
            m.is_static = true;
            i += 6;
            skipWs(s, i);
        }
        
        // Parse visibility
        if (i < s.size()) {
            char v = s[i];
            if (v == '+' || v == '-' || v == '#' || v == '~') {
                m.vis = v;
                i++;
            } else {
                m.vis = '+';
            }
        }
        
        // Rest is signature
        string rest = text::trim(s.substr(i));
        if (!rest.empty()) {
            m.sig = rest;
            members.push_back(m);
        }
    }
}

// ---- Main parser + renderer --------------------------------------------------

Lines renderClassDiagram(const Lines &src, const Options &opt) {
    vector<ClassDef> classes;
    vector<Relationship> rels;
    vector<Note> notes;
    char dir = 'T'; // default TB

    // ---- pass 1: parse direction, classes, relationships, notes ----------------
    size_t idx = 0;
    while (idx < src.size()) {
        string s = text::trim(src[idx]);
        if (s.empty()) { idx++; continue; }

        // Direction
        if (text::startsWith(s, "direction ")) {
            string d = text::trim(s.substr(10));
            if (d == "LR" || d == "RL") dir = 'L';
            else if (d == "BT") dir = 'B';
            idx++;
            continue;
        }

        // Namespace: skip (treat as a class group, simplified)
        if (text::startsWith(s, "namespace ")) {
            size_t pi = 8;
            while (pi < s.size() && !isspace((unsigned char)s[pi]) && s[pi] != '{')
                pi++;
            if (pi < s.size() && s[pi] == '{') {
                // Multi-line namespace: skip until closing brace
                int depth = 1;
                idx++;
                while (idx < src.size() && depth > 0) {
                    string nsLine = src[idx];
                    for (char c : nsLine) {
                        if (c == '{') depth++;
                        else if (c == '}') { depth--; if (depth == 0) break; }
                    }
                    idx++;
                }
            } else {
                idx++;
            }
            continue;
        }

        // Note: "text" for ClassName  or  note "text" : ClassName
        if (text::startsWith(s, "note ") || s == "note") {
            Note n;
            size_t i = (s == "note") ? 4 : 5;
            skipWs(s, i);

            // Check for quoted text
            if (i < s.size() && s[i] == '"') {
                size_t st = ++i;
                while (i < s.size() && s[i] != '"') i++;
                n.text = s.substr(st, i - st);
                if (i < s.size()) i++; // skip "
            } else {
                // Unquoted: read until " for " or end of line
                size_t start = i;
                while (i < s.size()) {
                    if (s[i] == ' ' && i + 4 <= s.size() && s.substr(i, 4) == "for") break;
                    i++;
                }
                n.text = text::trim(s.substr(start, i - start));
            }

            // Parse "for ClassName" or ": ClassName"
            skipWs(s, i);
            if (i < s.size() && s[i] == ':') {
                i++;
                skipWs(s, i);
            }
            if (i + 3 <= s.size() && s.substr(i, 3) == "for") {
                i += 3;
                skipWs(s, i);
            }
            if (i < s.size() && !isspace((unsigned char)s[i])) {
                n.forId = parseId(s, i);
            } else {
                // Try to parse class id after note text
                skipWs(s, i);
                if (i < s.size() && !isspace((unsigned char)s[i])) {
                    n.forId = parseId(s, i);
                }
            }

            if (!n.text.empty()) notes.push_back(n);
            idx++;
            continue;
        }

        // Relationship line: contains -- or ..> etc. (but not class declarations)
        bool hasRel = (s.find("--") != string::npos || s.find("..") != string::npos);
        if (hasRel && !text::startsWith(s, "class ")) {
            Relationship r;

            size_t i = 0;
            r.fromId = parseId(s, i);
            if (r.fromId.empty()) { idx++; continue; }

            // Find the relationship arrow by scanning forward for - or . chars
            // Arrow prefixes like o, *, <, | may appear before -- or ..
            while (i < s.size() && s[i] != '-' && s[i] != '.' && !isIdCh((unsigned char)s[i]))
                i++;
            // Skip any arrow prefix chars (o, *, etc.) that are id chars before the dashes
            while (i < s.size() && isIdCh((unsigned char)s[i]) && s[i] != '-')
                i++;

            if (i < s.size() && (s[i] == '-' || s[i] == '.')) {
                r.kindChar = s[i]; // '--' or '..'
                r.arrow = parseRelKind(s, i);
                // Skip past the arrow chars
                while (i < s.size() && (s[i] == '-' || s[i] == '.' || s[i] == '|' ||
                       s[i] == '<' || s[i] == '>' || s[i] == ')' || s[i] == 'o' ||
                       s[i] == '*' || s[i] == 'x'))
                    i++;

                // Parse optional cardinality/label after the arrow
                skipWs(s, i);
                if (i < s.size() && isdigit((unsigned char)s[i])) {
                    r.toCard = parseCardinality(s, i);
                    skipWs(s, i);
                    if (i < s.size() && s[i] == '"')
                        r.label = parseLabel(s, i);
                }
            }

            // Parse "to" class id
            skipWs(s, i);
            r.toId = parseId(s, i);

            if (!r.fromId.empty() && !r.toId.empty()) {
                rels.push_back(r);
            }
            idx++;
            continue;
        }

        // Class definition: "class Name { ... }" or inline "Name { ... }" or "Name : members..."
        bool isClassDecl = (text::startsWith(s, "class ") ||
                           (!isspace((unsigned char)s[0]) && s.find('{') != string::npos) ||
                           (!isspace((unsigned char)s[0]) && s.find(':') != string::npos));

        if (isClassDecl) {
            ClassDef cd;
            size_t i = 0;
            skipWs(s, i);
            string firstWord = parseId(s, i);

            if (firstWord == "class") {
                cd.name = parseId(s, i);
            } else {
                cd.name = firstWord;
            }
            cd.fullId = cd.name;

            // Check for qualified name with ::
            size_t peek = i;
            skipWs(s, peek);
            if (peek + 1 < s.size() && s[peek] == ':' && s[peek + 1] == ':') {
                peek += 2;
                string suffix = parseId(s, peek);
                if (!suffix.empty())
                    cd.fullId = cd.name + "::" + suffix;
            }

            // Parse body between { } or colon-separated members
            skipWs(s, i); // skip whitespace after class name
            // Skip optional quoted label: "label"
            if (i < s.size() && s[i] == '"') {
                i++;
                while (i < s.size() && s[i] != '"') i++;
                if (i < s.size()) i++; // skip closing "
                skipWs(s, i);
            }
            bool consumedLines = false;
            if (i < s.size() && s[i] == '{') {
                // Collect lines until closing brace
                vector<string> body;
                int depth = 1;
                // Check for content on same line after {
                string rest = text::trim(s.substr(i + 1));
                if (!rest.empty()) {
                    // Remove trailing }
                    if (rest.back() == '}') {
                        rest.pop_back();
                        depth--;
                    }
                    if (!text::trim(rest).empty()) body.push_back(text::trim(rest));
                }
                idx++;
                while (idx < src.size() && depth > 0) {
                    string line = text::trim(src[idx]);
                    for (char c : line) {
                        if (c == '{') depth++;
                        else if (c == '}') { depth--; break; }
                    }
                    string cleaned;
                    bool skipBraces = false;
                    for (char c : line) {
                        if (c == '{' || c == '}') { skipBraces = true; continue; }
                        cleaned += c;
                    }
                    if (!skipBraces && !text::trim(cleaned).empty())
                        body.push_back(text::trim(cleaned));
                    idx++;
                }
                consumedLines = true;
                parseClassMembers(body, cd.members);
            } else {
                skipWs(s, i); // skip whitespace before colon
                if (i < s.size() && s[i] == ':') {
                    // Check if this is inheritance (e.g., "Circle : Shape {")
                    size_t colonPos = i;
                    i++; // skip ':'
                    skipWs(s, i);
                    // Look ahead: if we see an identifier followed by '{', it's inheritance
                    size_t inheritStart = i;
                    string inheritName = parseId(s, i);
                    skipWs(s, i);
                    bool isInheritance = !inheritName.empty() && i < s.size() && s[i] == '{';
                    if (isInheritance) {
                        // Collect inheritance bases
                        cd.inherits.push_back(inheritName);
                        while (i < s.size()) {
                            skipWs(s, i);
                            if (i < s.size() && s[i] == ',') { i++; skipWs(s, i); }
                            else break;
                            string base = parseId(s, i);
                            if (!base.empty()) cd.inherits.push_back(base);
                        }
                        // Now parse the body between { }
                        vector<string> body;
                        int depth = 1;
                        string rest = text::trim(s.substr(i + 1));
                        if (!rest.empty()) {
                            if (rest.back() == '}') { rest.pop_back(); depth--; }
                            if (!text::trim(rest).empty()) body.push_back(text::trim(rest));
                        }
                        idx++;
                        while (idx < src.size() && depth > 0) {
                            string line = text::trim(src[idx]);
                            for (char c : line) {
                                if (c == '{') depth++;
                                else if (c == '}') { depth--; break; }
                            }
                            string cleaned;
                            bool skipBraces = false;
                            for (char c : line) {
                                if (c == '{' || c == '}') { skipBraces = true; continue; }
                                cleaned += c;
                            }
                            if (!skipBraces && !text::trim(cleaned).empty())
                                body.push_back(text::trim(cleaned));
                            idx++;
                        }
                        parseClassMembers(body, cd.members);
                    } else {
                        // Colon-separated members: ClassName : +field1 : -method()
                        i = colonPos + 1;
                        while (i < s.size()) {
                        skipWs(s, i);
                        size_t ms = i;
                        while (i < s.size() && s[i] != ':' && !isspace((unsigned char)s[i]))
                            i++;
                        string mem = text::trim(s.substr(ms, i - ms));
                        if (!mem.empty()) {
                            Member m;
                            char v = mem[0];
                            if (v == '+' || v == '-' || v == '#' || v == '~') {
                                m.vis = v; mem = mem.substr(1);
                            }
                            m.sig = text::trim(mem);
                            if (!m.sig.empty()) cd.members.push_back(m);
                        }
                        skipWs(s, i);
                        if (i < s.size() && s[i] == ':') i++;
                        }
                    }
                }
            }

            // Check for trailing relationship: "class A <|-- B"
            skipWs(s, i);
            if (i < s.size() && (s[i] == '<' || s[i] == '.')) {
                Relationship r;
                r.fromId = cd.name;
                r.arrow = parseRelKind(s, i);
                while (i < s.size() && (s[i] == '-' || s[i] == '.' || s[i] == '|' ||
                       s[i] == '<' || s[i] == '>' || s[i] == ')' || s[i] == 'o' ||
                       s[i] == '*' || s[i] == 'x'))
                    i++;
                skipWs(s, i);
                if (i < s.size() && isdigit((unsigned char)s[i])) {
                    r.toCard = parseCardinality(s, i);
                    skipWs(s, i);
                    if (i < s.size() && s[i] == '"')
                        r.label = parseLabel(s, i);
                }
                skipWs(s, i);
                r.toId = parseId(s, i);
                if (!r.toId.empty()) {
                    rels.push_back(r);
                }
            }

            // Don't add duplicate class names (e.g., "class A <|-- B" then "class A <|-- C")
            bool dup = false;
            for (auto &existing : classes) {
                if (existing.name == cd.name) { dup = true; break; }
            }
            if (!dup) classes.push_back(cd);
            if (!consumedLines) idx++; // for { branch, idx already advanced past closing brace
            continue;
        }

        // Skip any other lines (e.g., interface declarations, etc.)
        idx++;
    }

    // ---- DEBUG ----------------------------------------------------------
    // ---- end DEBUG ------------------------------------------------------

    // ---- pass 2: resolve class references --------------------------------------
    vector<ClassDef> classList; // indexed classes
    for (auto &cd : classes) {
        classList.push_back(cd);
    }
    
    // Add implicit classes referenced only in relationships
    for (auto &r : rels) {
        bool foundFrom = false, foundTo = false;
        for (auto &existing : classList) {
            if (existing.name == r.fromId) foundFrom = true;
            if (existing.name == r.toId) foundTo = true;
        }
        if (!foundFrom) {
            ClassDef implicitCd; implicitCd.name = r.fromId;
            classList.push_back(implicitCd);
        }
        if (!foundTo) {
            ClassDef implicitCd; implicitCd.name = r.toId;
            classList.push_back(implicitCd);
        }
    }
    
    map<string, int> nameToIdx;
    for (int i = 0; i < (int)classList.size(); i++) {
        nameToIdx[classList[i].name] = i;
        if (classList[i].fullId != classList[i].name)
            nameToIdx[classList[i].fullId] = i;
    }

    // Resolve relationship IDs to indices
    for (auto &r : rels) {
        if (nameToIdx.count(r.fromId)) r.fromIdx = nameToIdx[r.fromId];
        if (nameToIdx.count(r.toId)) r.toIdx = nameToIdx[r.toId];
    }

    // Resolve note IDs
    for (auto &n : notes) {
        if (nameToIdx.count(n.forId)) n.forIdx = nameToIdx[n.forId];
    }

    // ---- pass 3: compute layout ------------------------------------------------
    int gap = 2; // grid units between classes

    // Calculate bounding box for each class
    vector<tuple<int, int, int>> bounds; // (width, bodyH, totalH)
    for (auto &cd : classList) {
        int maxContentW = 0;
        for (auto &m : cd.members) {
            string displayStr = m.vis == '+' ? m.sig : visChar(m.vis) + m.sig;
            int w = text::displayWidth(displayStr);
            if (w > maxContentW) maxContentW = w;
        }
        int nameW = text::displayWidth(cd.name);
        int bodyW = max(maxContentW, nameW);
        // Add 2 for visibility padding/spacing
        bodyW += 2;
        // totalH = name(1) + separator(1) + members(n) + top/bottom border+padding(4)
        int totalH = max(5, 1 + 1 + (int)cd.members.size() + 4);  // min 5 rows for arrow room
        bounds.push_back({bodyW, (int)cd.members.size(), totalH});
    }

    // Group connected components and place them in columns (TB) or rows (LR)
    vector<vector<int>> components; // component -> class indices
    vector<int> visited(classList.size(), 0);

    for (int i = 0; i < (int)classList.size(); i++) {
        if (visited[i]) continue;
        vector<int> comp;
        queue<int> q;
        q.push(i);
        visited[i] = 1;
        while (!q.empty()) {
            int cur = q.front(); q.pop();
            comp.push_back(cur);
            for (auto &r : rels) {
                if (r.fromIdx == cur && !visited[r.toIdx]) {
                    visited[r.toIdx] = 1;
                    q.push(r.toIdx);
                }
                if (r.toIdx == cur && !visited[r.fromIdx]) {
                    visited[r.fromIdx] = 1;
                    q.push(r.fromIdx);
                }
            }
        }
        components.push_back(comp);
    }

    // Sort components by total width descending (largest first) for TB layout
    if (dir == 'T') {
        sort(components.begin(), components.end(), [&](const vector<int> &a, const vector<int> &b) {
            int wa = 0, wb = 0;
            for (int i : a) wa += get<0>(bounds[i]);
            for (int i : b) wb += get<0>(bounds[i]);
            return wa > wb;
        });
    }

    // Place components
    int xPos = 0, yPos = 0;
    vector<pair<int, int>> classPos(classList.size()); // (x, y) in grid units

    for (auto &comp : components) {
        if (dir == 'T') {
            // TB: stack classes vertically within column, columns side by side
            int compW = 0;
            for (int i : comp) compW = max(compW, get<0>(bounds[i]));
            yPos = 0;
            for (int i : comp) {
                auto &[w, bh, th] = bounds[i];
                classPos[i] = {xPos, yPos};
                yPos += th + 3;  // gap of 3 between boxes (for arrow room)
            }
            xPos += compW + 3;
        } else {
            // LR: stack classes horizontally in rows, rows stacked vertically
            int compH = 0;
            for (int i : comp) compH = max(compH, get<2>(bounds[i]));
            xPos = 0;
            for (int i : comp) {
                auto &[w, bh, th] = bounds[i];
                classPos[i] = {xPos, yPos};
                xPos += w + 3;  // gap of 1 between boxes (+2 from box width already included)
            }
            yPos += compH + gap;
        }
    }

    // ---- pass 4: render classes to canvas --------------------------------------
    Canvas cv(opt.glyphs());

    for (int ci = 0; ci < (int)classList.size(); ci++) {
        auto &[cx, cy] = classPos[ci];
        auto &[bw, bh, th] = bounds[ci];
        
        // Build all lines: name + separator + members
        Lines boxLines;
        boxLines.push_back(classList[ci].name);
        boxLines.push_back(""); // blank separator line
        for (auto &m : classList[ci].members) {
            boxLines.push_back(visChar(m.vis) + m.sig);
        }
        cv.box(cx, cy, bw + 2, th, BoxStyle::Square,
               boxLines, Align::Left);
    }

    // ---- pass 5: render relationships ------------------------------------------
    // Track spacing for multiple relationships from same class
    map<int, int> relOffset;  // classIdx -> next offset slot
    
    for (auto &r : rels) {
        if (r.fromIdx < 0 || r.toIdx < 0) continue;

        auto &[fx, fy] = classPos[r.fromIdx];
        auto &[tx, ty] = classPos[r.toIdx];
        auto &[fw, fw2, fh] = bounds[r.fromIdx];
        auto &[tw, tw2, th] = bounds[r.toIdx];

        int fromCx = fx + (fw + 2) / 2;
        int fromCy = fy + fh / 2;
        int toCx = tx + (tw + 2) / 2;
        int toCy = ty + th / 2;

        // Clamp endpoints to class box edges (Canvas::line only handles 8-dir)
        if (dir == 'T') {
            if (fromCy < toCy) {
                fromCy = fy + fh - 1;  // bottom of from
                toCy = ty + 1;          // top of to
            } else {
                fromCy = fy + 1;        // top of from
                toCy = ty + th - 1;     // bottom of to
            }
        } else {
            if (fromCx < toCx) {
                fromCx = fx + fw + 1;
                toCx = tx + 1;
            } else {
                fromCx = fx + 1;
                toCx = tx + tw + 1;
            }
        }

        // Draw line between edges (Canvas::line only handles 8-dir, so use hline/lifeline)
        int dx = toCx - fromCx;
        int dy = toCy - fromCy;
        if (dir == 'T') {
            // Vertical relationship: lifeline in the gap between boxes
            // Offset multiple relationships horizontally to avoid overlap
            int offset = relOffset[r.fromIdx]++ * 3;  // 3 units apart
            int lineX = fromCx + offset;
            int fromBot = fy + fh;  // row after bottom of source box
            int toTop = ty;          // top border of dest box
            ascii::Heading heading = calcHeading(0, dy);
            if (fromBot < toTop) {
                // Source above dest: draw down
                cv.lifeline(lineX, fromBot, toTop - 1);
                cv.arrowHead(lineX, ty - 1, heading);  // above dest class
            } else if (fromBot > toTop) {
                // Source below dest: draw up
                cv.lifeline(lineX, toTop + 1, fromBot - 1);
                cv.arrowHead(lineX, fy + fh - 1, heading);  // below source class
            } else {
                // Same row - shouldn't happen in TB but handle gracefully
                cv.arrowHead(lineX, ty - 1, heading);
            }
        } else {
            // Horizontal: hline in the gap between boxes, offset vertically to avoid overlap
            int vOffset = relOffset[r.fromIdx]++;  // 1 unit apart for LR
            int lineY = fy + fh / 2 + vOffset;  // center of source box (same row as dest)
            int leftX = fx + fw + 2;  // right edge of source box (fw+2 = actual rendered width)
            int rightX = tx;          // left edge of dest box
            if (leftX < rightX)
                cv.hline(leftX, rightX - 1, lineY);
            // Place arrowhead in the gap between boxes
            ascii::Heading heading = calcHeading(dx, 0);
            if (dx > 0) {
                int ax = leftX + 1;  // one column right of source box (in gap)
                cv.arrowHead(ax, lineY, heading);
            } else {
                int ax = rightX - 1;  // one column left of dest class (in gap)
                cv.arrowHead(ax, lineY, heading);
            }
        }
    }

    // ---- pass 6: render notes --------------------------------------------------
    map<int, int> classNoteY;  // per-class targeted note y-positions
    for (size_t k = 0; k < classList.size(); k++) {
        auto &[fx, fy] = classPos[k];
        auto &[fw, fw2, fh] = bounds[k];
        classNoteY[k] = fy + fh + 1;
    }
    // Find the lowest targeted note position to start untargeted notes below
    int maxTargetedNoteY = 0;
    for (auto &p : classNoteY) maxTargetedNoteY = max(maxTargetedNoteY, p.second);
    int freeNoteY = maxTargetedNoteY + 4;  // gap after lowest targeted note
    int freeNoteX = 0;
    if (!components.empty() && !components.back().empty()) {
        int lastIdx = components.back().back();
        auto &[flx, fly] = classPos[lastIdx];
        auto &[flw, flw2, flh] = bounds[lastIdx];
        freeNoteX = flx + flw + 3;
    }

    for (auto &n : notes) {
        int nx = 0, ny = 0;
        if (n.forIdx >= 0 && n.forIdx < (int)classList.size()) {
            auto &[fx, fy] = classPos[n.forIdx];
            auto &[fw, fw2, fh] = bounds[n.forIdx];
            // Place note below the class, shifted right to avoid lifelines
            nx = fx + fw + 3;
            ny = classNoteY[n.forIdx];
            classNoteY[n.forIdx] += 4;  // stack subsequent notes downward
        } else {
            // No target: place in free space, stacking downward
            nx = freeNoteX;
            ny = freeNoteY;
            freeNoteY += 4;  // minimum note height + gap
        }
        vector<string> noteLines = labelLines(n.text);
        int noteW = 0;
        for (auto &l : noteLines) {
            int w = text::displayWidth(l);
            if (w > noteW) noteW = w;
        }
        cv.box(nx, ny, noteW + 2, (int)noteLines.size() + 2, BoxStyle::Square,
               noteLines, ascii::Align::Left);
    }

    // ---- pass 7: render to rows ------------------------------------------------
    auto rows = cv.render();

    // Trim trailing blank lines
    while (!rows.empty()) {
        bool allBlank = true;
        for (char c : rows.back())
            if (!isspace((unsigned char)c)) { allBlank = false; break; }
        if (allBlank) rows.pop_back();
        else break;
    }

    return rows;
}

} // namespace mermaid::detail
