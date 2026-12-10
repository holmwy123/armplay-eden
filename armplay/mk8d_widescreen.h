// ArmPlay: Mario Kart 8 Deluxe widescreen UI builder (our own work, GPL-3.0-or-later like Eden).
// Takes the game's ORIGINAL UI archives (read from the user's own romfs, in memory) and returns widescreen versions of the ones
// that change, for a screen of aspect ratio `ratio` (k = ratio / (16/9)). Nothing is read from or written to the game files.
// Pure standard C++: no Eden types, so it can be tested on its own.
//
// Layout rules (learned by testing on real screens, see the project notes):
//  - normal layouts: root x-scale /= k (drawn back at 16:9 shape, the screen stretch of k cancels it)
//  - background layouts: root y-scale *= k (fills the wide screen, cropped top and bottom)
//  - background parts / full-size panes inside a normal layout: x (and y) scale *= k
//  - race HUD corner items are pushed out to the new screen corners
#pragma once
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <functional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace ArmPlayWs {

using Bytes = std::vector<uint8_t>;

inline uint32_t Rd32(const Bytes& d, size_t o) { uint32_t v; std::memcpy(&v, &d[o], 4); return v; }
inline uint16_t Rd16(const Bytes& d, size_t o) { uint16_t v; std::memcpy(&v, &d[o], 2); return v; }
inline double RdF(const Bytes& d, size_t o) { float v; std::memcpy(&v, &d[o], 4); return v; }
inline void WrF(Bytes& d, size_t o, double v) { float f = static_cast<float>(v); std::memcpy(&d[o], &f, 4); }
inline void Wr32(Bytes& d, size_t o, uint32_t v) { std::memcpy(&d[o], &v, 4); }
inline uint32_t Be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }

// ---------------------------------------------------------------- Yaz0
inline bool Yaz0Decode(const Bytes& d, Bytes& out) {
    if (d.size() < 16 || std::memcmp(d.data(), "Yaz0", 4) != 0) return false;
    const size_t n = Be32(&d[4]);
    out.clear();
    out.reserve(n);
    size_t i = 16;
    while (out.size() < n) {
        if (i >= d.size()) return false;
        const uint8_t f = d[i++];
        for (int b = 0; b < 8 && out.size() < n; ++b) {
            if (f & (0x80 >> b)) {
                if (i >= d.size()) return false;
                out.push_back(d[i++]);
            } else {
                if (i + 1 >= d.size()) return false;
                const uint8_t b1 = d[i], b2 = d[i + 1];
                i += 2;
                const size_t dist = ((size_t(b1 & 0xF) << 8) | b2) + 1;
                size_t ln = b1 >> 4;
                if (ln == 0) {
                    if (i >= d.size()) return false;
                    ln = size_t(d[i++]) + 0x12;
                } else {
                    ln += 2;
                }
                if (dist > out.size()) return false;
                size_t s = out.size() - dist;
                for (size_t q = 0; q < ln; ++q) out.push_back(out[s + q]);
            }
        }
    }
    return true;
}
// A valid Yaz0 stream made only of literals: no search, so it is fast; the game decodes it like any other.
inline Bytes Yaz0EncodeLiteral(const Bytes& d, uint32_t align) {
    Bytes out;
    out.reserve(16 + d.size() + d.size() / 8 + 2);
    const uint8_t hdr[16] = {'Y', 'a', 'z', '0', uint8_t(d.size() >> 24), uint8_t(d.size() >> 16), uint8_t(d.size() >> 8), uint8_t(d.size()),
                             uint8_t(align >> 24), uint8_t(align >> 16), uint8_t(align >> 8), uint8_t(align), 0, 0, 0, 0};
    out.insert(out.end(), hdr, hdr + 16);
    for (size_t i = 0; i < d.size(); i += 8) {
        const size_t n = std::min<size_t>(8, d.size() - i);
        out.push_back(n < 8 ? uint8_t((0xFF << (8 - n)) & 0xFF) : 0xFF);
        out.insert(out.end(), d.begin() + i, d.begin() + i + n);
    }
    return out;
}

// ---------------------------------------------------------------- SARC (little endian)
struct SarcFile { std::string name; Bytes data; };
struct Sarc {
    uint16_t ver = 0x100;
    uint32_t hashmul = 0x65;
    std::vector<SarcFile> files;
};
inline uint32_t SarcHash(const std::string& n, uint32_t m) {
    uint32_t h = 0;
    for (unsigned char c : n) h = h * m + c;
    return h;
}
inline bool IsHashName(const std::string& n) { return n.size() == 13 && n.compare(0, 5, "hash_") == 0; }
inline bool SarcParse(const Bytes& d, Sarc& s) {
    if (d.size() < 0x20 || std::memcmp(d.data(), "SARC", 4) != 0) return false;
    if (!(d[6] == 0xFF && d[7] == 0xFE)) return false;   // only little endian (Switch)
    const uint32_t dataoff = Rd32(d, 0xC);
    s.ver = Rd16(d, 0x10);
    const size_t sfat = 0x14;
    const uint16_t cnt = Rd16(d, sfat + 6);
    s.hashmul = Rd32(d, sfat + 8);
    const size_t sfnt = sfat + 12 + 16 * size_t(cnt);
    s.files.clear();
    for (uint16_t i = 0; i < cnt; ++i) {
        const size_t o = sfat + 12 + 16 * size_t(i);
        if (o + 16 > d.size()) return false;
        const uint32_t h = Rd32(d, o), off = Rd32(d, o + 4), a = Rd32(d, o + 8), b = Rd32(d, o + 12);
        SarcFile f;
        if (off >> 24) {
            size_t ns = sfnt + 8 + size_t(off & 0xFFFFFF) * 4, ne = ns;
            while (ne < d.size() && d[ne]) ++ne;
            f.name.assign(reinterpret_cast<const char*>(&d[ns]), ne - ns);
        } else {
            char buf[16];
            std::snprintf(buf, sizeof buf, "hash_%08x", h);
            f.name = buf;
        }
        if (dataoff + size_t(b) > d.size() || a > b) return false;
        f.data.assign(d.begin() + dataoff + a, d.begin() + dataoff + b);
        s.files.push_back(std::move(f));
    }
    return true;
}
inline uint32_t SarcSortKey(const SarcFile& f, uint32_t m) {
    return IsHashName(f.name) ? uint32_t(std::stoul(f.name.substr(5), nullptr, 16)) : SarcHash(f.name, m);
}
inline Bytes SarcBuild(const Sarc& s) {
    std::vector<const SarcFile*> fl;
    for (auto& f : s.files) fl.push_back(&f);
    std::stable_sort(fl.begin(), fl.end(), [&](const SarcFile* a, const SarcFile* b) { return SarcSortKey(*a, s.hashmul) < SarcSortKey(*b, s.hashmul); });
    Bytes names, data;
    struct Ent { uint32_t h, off, a, b; };
    std::vector<Ent> ents;
    for (auto* f : fl) {
        while (data.size() % 0x80) data.push_back(0);
        const uint32_t no = uint32_t(names.size() / 4);
        const bool hn = IsHashName(f->name);
        const uint32_t hv = SarcSortKey(*f, s.hashmul);
        ents.push_back({hv, hn ? 0u : (0x01000000u | no), uint32_t(data.size()), uint32_t(data.size() + f->data.size())});
        if (!hn) {
            names.insert(names.end(), f->name.begin(), f->name.end());
            names.push_back(0);
            while (names.size() % 4) names.push_back(0);
        }
        data.insert(data.end(), f->data.begin(), f->data.end());
    }
    Bytes sfat(12 + 16 * ents.size()), sfnt(8 + names.size());
    std::memcpy(&sfat[0], "SFAT", 4);
    const uint16_t hs = 12, cnt = uint16_t(ents.size());
    std::memcpy(&sfat[4], &hs, 2);
    std::memcpy(&sfat[6], &cnt, 2);
    Wr32(sfat, 8, s.hashmul);
    for (size_t i = 0; i < ents.size(); ++i) {
        Wr32(sfat, 12 + 16 * i, ents[i].h);
        Wr32(sfat, 12 + 16 * i + 4, ents[i].off);
        Wr32(sfat, 12 + 16 * i + 8, ents[i].a);
        Wr32(sfat, 12 + 16 * i + 12, ents[i].b);
    }
    std::memcpy(&sfnt[0], "SFNT", 4);
    const uint16_t nh = 8, z = 0;
    std::memcpy(&sfnt[4], &nh, 2);
    std::memcpy(&sfnt[6], &z, 2);
    if (!names.empty()) std::memcpy(&sfnt[8], names.data(), names.size());
    size_t dataoff = 0x14 + sfat.size() + sfnt.size();
    while (dataoff % 0x80) ++dataoff;
    const size_t total = dataoff + data.size();
    Bytes out(0x14, 0);
    std::memcpy(&out[0], "SARC", 4);
    const uint16_t h14 = 0x14;
    std::memcpy(&out[4], &h14, 2);
    out[6] = 0xFF;
    out[7] = 0xFE;
    Wr32(out, 8, uint32_t(total));
    Wr32(out, 12, uint32_t(dataoff));
    std::memcpy(&out[16], &s.ver, 2);
    out.insert(out.end(), sfat.begin(), sfat.end());
    out.insert(out.end(), sfnt.begin(), sfnt.end());
    out.resize(dataoff, 0);
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

// ---------------------------------------------------------------- FLYT (BFLYT) layouts
struct Pane {
    std::string name;
    double t[3], s[2], size[2];
};
struct Node {
    size_t p;
    std::string kind;
    Pane q;
    std::vector<size_t> kids;   // indices into the node list
};
inline bool IsPaneKind(const std::string& m) { return m == "pan1" || m == "pic1" || m == "bnd1" || m == "txt1" || m == "wnd1" || m == "prt1"; }
inline Pane ReadPane(const Bytes& c, size_t p) {
    Pane q;
    q.name.assign(reinterpret_cast<const char*>(&c[p + 0xC]), strnlen(reinterpret_cast<const char*>(&c[p + 0xC]), 24));
    for (int i = 0; i < 3; ++i) q.t[i] = RdF(c, p + 0x2C + 4 * i);
    for (int i = 0; i < 2; ++i) q.s[i] = RdF(c, p + 0x44 + 4 * i);
    for (int i = 0; i < 2; ++i) q.size[i] = RdF(c, p + 0x4C + 4 * i);
    return q;
}
inline std::string PartName(const Bytes& c, size_t p) {
    const uint32_t pc = Rd32(c, p + 0x54);
    const size_t o = p + 0x60 + 0x28 * size_t(pc);
    if (o >= c.size()) return "";
    size_t e = o;
    while (e < c.size() && e < o + 0x40 && c[e]) ++e;
    return std::string(reinterpret_cast<const char*>(&c[o]), e - o);
}
inline bool NameHasBG(const std::string& n) {   // re.compile(r'BG|Background|Blur|Fade', re.I)
    std::string l;
    for (char ch : n) l.push_back(char(std::tolower((unsigned char)ch)));
    return l.find("bg") != std::string::npos || l.find("background") != std::string::npos || l.find("blur") != std::string::npos || l.find("fade") != std::string::npos;
}
inline bool StartsWith(const std::string& s, const char* p) { return s.compare(0, std::strlen(p), p) == 0; }

// returns false when the layout is left alone (out stays empty)
inline bool FixFlyt(const Bytes& in, double k, const std::string& name, Bytes& out) {
    Bytes c = in;
    std::vector<Node> nodes;
    std::vector<size_t> stack;
    double W = 1280.0, H = 720.0;
    if (c.size() < 0x14) return false;
    {
        size_t p = Rd16(c, 6);
        const uint16_t cnt = Rd16(c, 0x10);
        size_t last = 0;
        for (uint16_t i = 0; i < cnt; ++i) {
            if (p + 8 > c.size()) return false;
            const std::string m(reinterpret_cast<const char*>(&c[p]), 4);
            const uint32_t sz = Rd32(c, p + 4);
            if (m == "lyt1") {
                W = RdF(c, p + 0xC);
                H = RdF(c, p + 0x10);
            } else if (IsPaneKind(m)) {
                if (p + 0x54 > c.size()) return false;
                Node n;
                n.p = p;
                n.kind = m;
                n.q = ReadPane(c, p);
                nodes.push_back(std::move(n));
                if (!stack.empty()) nodes[stack.back()].kids.push_back(nodes.size() - 1);
                last = nodes.size() - 1;
            } else if (m == "pas1") {
                stack.push_back(last);
            } else if (m == "pae1") {
                if (!stack.empty()) stack.pop_back();
            }
            if (sz == 0) return false;
            p += sz;
        }
    }
    if (nodes.empty()) return false;
    if (name == "cm_Fade_Pause_00") return false;   // frozen-frame fader: must stay exactly 1:1 with the screen
    auto X = [&](const Node& n, size_t off, double v) { WrF(c, n.p + off, v); };
    auto child = [&](const Node& n, size_t i) -> const Node& { return nodes[n.kids[i]]; };

    if (name == "mn_L_CharaWin_00") {
        // game code opens this layout and places the cursor from raw translations (ignoring scales): squeeze the button parts, not the root
        const Node* sc = nullptr;
        for (auto& n : nodes) if (n.q.name == "N_SC_00") { sc = &n; break; }
        if (!sc) return false;
        for (size_t ci = 0; ci < sc->kids.size(); ++ci) {
            const Node& ch = child(*sc, ci);
            if (ch.q.name == "N_Change_02") {
                for (size_t gi = 0; gi < ch.kids.size(); ++gi) {
                    const Node& g = child(ch, gi);
                    if (g.q.name == "N_CharaMii_00" || g.q.name == "N_MiiSuit_00") {
                        for (size_t bi = 0; bi < g.kids.size(); ++bi) { const Node& b = child(g, bi); X(b, 0x44, b.q.s[0] / k); }
                    } else if (g.q.name == "N_WinLight_00") {
                    } else {
                        X(g, 0x44, g.q.s[0] / k);
                    }
                }
            } else if (ch.q.name == "N_WinBlack_00" || ch.q.name == "N_Change_00" || ch.q.name == "N_WinLight_00") {
            } else {
                X(ch, 0x44, ch.q.s[0] / k);
            }
        }
        for (size_t i = 1; i < nodes.size(); ++i) {
            const Node& n = nodes[i];
            if (n.kind == "wnd1" && !StartsWith(n.q.name, "W_Load")) X(n, 0x4C, n.q.size[0] * k);
        }
        out = std::move(c);
        return true;
    }

    const Node& root = nodes[0];
    const bool bg = NameHasBG(name) && name.find("_Page_") == std::string::npos;
    auto S = [&](const Node& n, int i, double v) { WrF(c, n.p + 0x44 + 4 * i, v); };
    const bool title = name == "mn_TitleScene_00";
    if (bg) {
        S(root, 1, root.q.s[1] * k);
    } else if (title) {
        for (size_t i = 1; i < nodes.size(); ++i) {
            const Node& n = nodes[i];
            if (n.q.name == "N_All_00" || n.q.name == "N_PressABtn_00" || n.q.name == "N_Capture_00") S(n, 0, n.q.s[0] / k);
        }
        for (auto& n : nodes) if (n.q.name == "N_PressABtn_00") { WrF(c, n.p + 0x2C, n.q.t[0] / k); break; }
    } else {
        S(root, 0, root.q.s[0] / k);
    }
    if (name == "cm_Fade_00") {
        for (size_t i = 1; i < nodes.size(); ++i) {
            const Node& n = nodes[i];
            if (n.q.name == "N_Load_B" || n.q.name == "N_Load_W" || n.q.name == "P_TitleLogo_00") {
                S(n, 0, n.q.s[0] / k);
                S(n, 1, n.q.s[1] / k);
                WrF(c, n.p + 0x30, n.q.t[1] / k);
            }
        }
    }
    if (bg) {
        for (size_t i = 1; i < nodes.size(); ++i) {
            const Node& n = nodes[i];
            if ((n.kind == "pan1" || n.kind == "pic1") && n.q.name.find("Capture") != std::string::npos && n.q.size[0] >= 0.98 * W && n.q.size[1] >= 0.98 * H)
                S(n, 1, n.q.s[1] / k);
        }
    }
    std::set<size_t> handled;
    for (size_t i = 1; i < nodes.size(); ++i) {
        const Node& n = nodes[i];
        const Pane& q = n.q;
        if (handled.count(n.p)) continue;
        if (n.kind == "prt1") {
            const std::string pn = PartName(c, n.p);
            if (!bg && pn == "cm_Fade_Pause_00") S(n, 0, q.s[0] * k);
            else if (!bg && NameHasBG(pn)) { S(n, 0, q.s[0] * k); S(n, 1, q.s[1] * k); }
        } else if (!bg && !title && n.kind == "pan1" && StartsWith(q.name, "N_Capture") && q.size[0] >= 0.98 * W && q.size[1] >= 0.98 * H) {
            S(n, 0, q.s[0] * k);
        } else if (!bg && !title && (n.kind == "pic1" || n.kind == "wnd1") && q.size[0] >= 0.98 * W && std::fabs(q.t[0]) < 1) {
            const bool full = q.size[1] >= 0.98 * H && std::fabs(q.t[1]) < 1;
            if (full || q.size[1] < 0.98 * H) {
                S(n, 0, q.s[0] * k);
                if (full) S(n, 1, q.s[1] * k);
                for (size_t ci = 0; ci < n.kids.size(); ++ci) {
                    const Node& ch = child(n, ci);
                    const Pane& cq = ch.q;
                    if (full && ch.kind == "pic1" && cq.size[0] >= 0.98 * W && std::fabs(cq.t[0]) < 1 && cq.size[1] < 0.98 * H) {
                        // full-width tiled strip on a cover layer: keep it full width and repeat its texture k times so tiles keep their shape
                        handled.insert(ch.p);
                        WrF(c, ch.p + 0x48, cq.s[1] / k);
                        WrF(c, ch.p + 0x30, cq.t[1] / k);
                        const int tcn = c[ch.p + 0x66];
                        for (int ti = 0; ti < tcn; ++ti) {
                            const size_t o = ch.p + 0x68 + 32 * size_t(ti);
                            if (o + 32 > c.size()) break;
                            double u[8];
                            for (int j = 0; j < 8; ++j) u[j] = RdF(c, o + 4 * j);
                            const double uc = (u[0] + u[2]) / 2;
                            for (int j : {0, 2, 4, 6}) u[j] = uc + (u[j] - uc) * k;
                            for (int j = 0; j < 8; ++j) WrF(c, o + 4 * j, u[j]);
                        }
                        continue;
                    }
                    WrF(c, ch.p + 0x44, cq.s[0] / k);
                    WrF(c, ch.p + 0x2C, cq.t[0] / k);
                    if (full) { WrF(c, ch.p + 0x48, cq.s[1] / k); WrF(c, ch.p + 0x30, cq.t[1] / k); }
                }
            }
        } else if (name == "rc_RaceView_Cmn_00" && StartsWith(q.name, "P_Partition")) {
            S(n, 0, q.s[0] * k);
        }
    }
    if (name == "mn_CharaKartSlct_Multi" || name == "mn_CharaKartSlct_WiFi") {
        // name plates are placed by game code under the pedestals (raw sum of translations): move each player group and shift the other children back
        for (size_t pi = 0; pi < root.kids.size(); ++pi) {
            const Node& pl = child(root, pi);
            if (!StartsWith(pl.q.name, "N_Player_")) continue;
            const double tp = pl.q.t[0];
            double tn = 0;
            bool have = false;
            for (size_t ci = 0; ci < pl.kids.size(); ++ci) if (StartsWith(child(pl, ci).q.name, "L_Name_")) { tn = child(pl, ci).q.t[0]; have = true; break; }
            if (!have) continue;
            const double tp2 = (tp + tn) * k - tn, d = tp - tp2;
            WrF(c, pl.p + 0x2C, tp2);
            for (size_t ci = 0; ci < pl.kids.size(); ++ci) {
                const Node& ch = child(pl, ci);
                if (!StartsWith(ch.q.name, "L_Name_")) WrF(c, ch.p + 0x2C, ch.q.t[0] + d);
            }
        }
    }
    static const std::set<std::string> HUD = {"rc_RaceView_1P_00", "rc_RaceView_2P_Ml", "rc_RaceView_4P_Ml", "rc_RaceView_Cmn_00"};
    if (HUD.count(name)) {
        const double sh = (W / 2) * (k - 1);
        std::function<void(const Node&)> walk = [&](const Node& n) {
            for (size_t ci = 0; ci < n.kids.size(); ++ci) {
                const Node& ch = child(n, ci);
                const double tx = ch.q.t[0];
                if (StartsWith(ch.q.name, "N_All") || StartsWith(ch.q.name, "P_Partition")) continue;
                if (std::fabs(tx) > 0.2 * (W / 2) && ch.q.size[0] < 0.8 * W) WrF(c, ch.p + 0x2C, tx + (tx > 0 ? sh : -sh));
                else if (std::fabs(tx) < 0.5) walk(ch);
            }
        };
        walk(root);
    }
    out = std::move(c);
    return true;
}

// Yaz0 (or plain) SARC holding FLYT layouts -> patched Yaz0. Returns false if nothing in it changes.
inline bool InnerPatch(const Bytes& z, const std::string& name, double k, Bytes& out) {
    const bool yz = z.size() >= 4 && std::memcmp(z.data(), "Yaz0", 4) == 0;
    Bytes x;
    if (yz) { if (!Yaz0Decode(z, x)) return false; } else x = z;
    if (x.size() < 0x20 || std::memcmp(x.data(), "SARC", 4) != 0) return false;
    const uint16_t cnt = Rd16(x, 0x14 + 6);
    const uint32_t dataoff = Rd32(x, 0xC);
    bool done = false;
    for (uint16_t i = 0; i < cnt; ++i) {
        const size_t o = 0x14 + 12 + 16 * size_t(i);
        const uint32_t a = Rd32(x, o + 8), b = Rd32(x, o + 12);
        if (size_t(dataoff) + b > x.size() || a + 4 > b) continue;
        if (std::memcmp(&x[dataoff + a], "FLYT", 4) != 0) continue;
        Bytes in(x.begin() + dataoff + a, x.begin() + dataoff + b), res;
        if (FixFlyt(in, k, name, res) && res.size() == in.size()) { std::memcpy(&x[dataoff + a], res.data(), res.size()); done = true; }
    }
    if (!done) return false;
    out = Yaz0EncodeLiteral(x, yz ? Be32(&z[8]) : 0);
    return true;
}
inline std::string Stem(const std::string& n) { return n.size() > 4 && n.compare(n.size() - 4, 4, ".szs") == 0 ? n.substr(0, n.size() - 4) : n; }
inline std::string Base(const std::string& p) { const auto i = p.rfind('/'); return i == std::string::npos ? p : p.substr(i + 1); }

// one UI archive (.sarc holding .szs layouts, or a lone .szs) -> patched bytes; false if nothing changes
inline bool PatchArchive(const std::string& rel, const Bytes& data, double k, Bytes& out) {
    if (data.size() >= 4 && std::memcmp(data.data(), "SARC", 4) == 0) {
        Sarc s;
        if (!SarcParse(data, s)) return false;
        int n = 0;
        for (auto& f : s.files) {
            if (f.name.size() > 4 && f.name.compare(f.name.size() - 4, 4, ".szs") == 0) {
                Bytes r;
                if (InnerPatch(f.data, Stem(f.name), k, r)) { f.data = std::move(r); ++n; }
            }
        }
        if (!n) return false;
        out = SarcBuild(s);
        return true;
    }
    if (data.size() >= 4 && std::memcmp(data.data(), "Yaz0", 4) == 0) return InnerPatch(data, Stem(Base(rel)), k, out);
    return false;
}

// The archives that change (found by running every UI archive of the game through the rules above: 11 shared ones plus 4 per language).
inline const std::vector<std::string>& SharedArchives() {
    static const std::vector<std::string> v = {
        "UI/cmn/menu_title/mnt_L_MenuTitle_00.szs", "UI/cmn/menu.sarc", "UI/cmn/bgm_player.sarc", "UI/cmn/trial/mn_DemoTitle_00.szs",
        "UI/cmn/common.sarc", "UI/cmn/race.sarc", "UI/cmn/boot/bt_TitleLoading_00.szs", "UI/cmn/am.sarc", "UI/cmn/tv.sarc",
        "UI/cmn/trial/mn_DemoThankyou_00.szs", "UI/cmn/tv_result.sarc", "UI/cmn/trial/mn_DemoTopMenuNX_00.szs",
        "UI/cmn/ending.sarc", "UI/cmn/trial/mn_L_DemoStartBtn_00.szs"};
    return v;
}
inline const std::vector<std::string>& Languages() {
    static const std::vector<std::string> v = {"CNzh", "EUde", "EUen", "EUes", "EUfr", "EUit", "EUnl", "EUpt", "EUru", "JPja", "KRko", "TWzh", "USen", "USes", "USfr"};
    return v;
}
inline std::vector<std::string> TargetPaths() {
    std::vector<std::string> t = SharedArchives();
    for (auto& l : Languages())
        for (const char* f : {"menu.sarc", "ending.sarc", "race.sarc", "tv.sarc"}) t.push_back("UI/" + l + "/" + f);
    return t;
}

// read(path, bytes) returns false when the game has no such file. Returns {path, new bytes} for every archive that changes.
inline std::vector<std::pair<std::string, Bytes>> BuildAll(double ratio, const std::function<bool(const std::string&, Bytes&)>& read) {
    std::vector<std::pair<std::string, Bytes>> res;
    const double k = ratio / (16.0 / 9.0);
    if (!(k > 1.0001 && k < 4.0)) return res;   // 16:9 or narrower needs nothing
    for (const auto& rel : TargetPaths()) {
        Bytes in, out;
        if (!read(rel, in)) continue;
        if (PatchArchive(rel, in, k, out)) res.emplace_back(rel, std::move(out));
    }
    return res;
}

} // namespace ArmPlayWs
