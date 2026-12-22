/* C++ version of tools/recomp/armgen.py, included by translate.cpp. Must generate the same text,
 * function by function. The comments are in the script. */

typedef long long A; /* an address, or any other integer of the script (they may exceed 32 bits) */

static std::string F(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    return std::string(buf);
}

/* "%08X" % v, with Python's format for negative numbers */
static std::string X8(A v)
{
    if (v < 0) return F("-%07llX", (unsigned long long)-v);
    return F("%08llX", (unsigned long long)v);
}

static std::string hx(A v) { return F("0x%08Xu", (unsigned)(v & 0xFFFFFFFFll)); }
static std::string R(int n) { return F("c->r[%d]", n); }
static bool has(const std::string &s, const char *what) { return s.find(what) != std::string::npos; }
static bool isword(char ch) { return isalnum((unsigned char)ch) || ch == '_'; }

static std::string replace_all(const std::string &s, const std::string &old, const std::string &rep)
{
    std::string out;
    size_t at = 0, f;
    while ((f = s.find(old, at)) != std::string::npos) {
        out.append(s, at, f - at);
        out += rep;
        at = f + old.size();
    }
    out.append(s, at, std::string::npos);
    return out;
}

static std::string join(const std::vector<std::string> &v, const char *sep)
{
    std::string out;
    for (size_t i = 0; i < v.size(); i++) {
        if (i) out += sep;
        out += v[i];
    }
    return out;
}

static unsigned crc32_of(const unsigned char *p, size_t n)
{
    static unsigned table[256];
    unsigned crc = 0xFFFFFFFFu;
    if (table[1] == 0) {
        for (unsigned i = 0; i < 256; i++) {
            unsigned c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    }
    while (n--) crc = table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

static const char *const COND[16] = {"c->z", "!c->z", "c->cf", "!c->cf", "c->n", "!c->n", "c->v", "!c->v",
                                     "(c->cf && !c->z)", "(!c->cf || c->z)", "(c->n == c->v)", "(c->n != c->v)",
                                     "(!c->z && c->n == c->v)", "(c->z || c->n != c->v)", NULL, NULL};

/* ---- Image ---- */

struct Part {
    A base;
    const unsigned char *data;
    size_t len;
};

struct Image {
    std::vector<Part> parts; /* sorted by base */

    Image() {}
    explicit Image(const std::vector<Part> &p) : parts(p)
    {
        std::sort(parts.begin(), parts.end(), [](const Part &a, const Part &b) { return a.base < b.base; });
    }
    const Part *find(A addr, A size) const
    {
        for (size_t i = 0; i < parts.size(); i++)
            if (parts[i].base <= addr && addr + size <= parts[i].base + (A)parts[i].len) return &parts[i];
        return NULL;
    }
    bool u32(A addr, unsigned *out) const
    {
        const Part *p = find(addr, 4);
        if (p == NULL) return false;
        const unsigned char *d = p->data + (addr - p->base);
        *out = d[0] | (d[1] << 8) | (d[2] << 16) | ((unsigned)d[3] << 24);
        return true;
    }
    bool u16(A addr, unsigned *out) const
    {
        const Part *p = find(addr, 2);
        if (p == NULL) return false;
        const unsigned char *d = p->data + (addr - p->base);
        *out = d[0] | (d[1] << 8);
        return true;
    }
    bool has32(A addr) const { return find(addr, 4) != NULL; }
    /* The CRC-32 of the words from a up to e. False if any of them is outside the image. */
    bool crc(A a, A e, unsigned *out) const
    {
        std::vector<unsigned char> b;
        for (A x = a; x < e; x += 4) {
            unsigned w;
            if (!u32(x, &w)) return false;
            b.push_back((unsigned char)w), b.push_back((unsigned char)(w >> 8));
            b.push_back((unsigned char)(w >> 16)), b.push_back((unsigned char)(w >> 24));
        }
        *out = crc32_of(b.empty() ? NULL : &b[0], b.size());
        return true;
    }
};

static unsigned ror32(unsigned v, int n)
{
    n &= 31;
    return n ? (v >> n) | (v << (32 - n)) : v;
}

/* ---- Natives (armgen.py, NATIVE) ---- */

struct Native {
    unsigned at;
    const char *fn;
    bool np;
    unsigned end, crc;
};
static const Native NATIVE[] = {
    {0x02001720, "rt_native_lookat", false, 0x02001834, 0x29A4B39F},
    {0x02001FB0, "rt_fx_div", false, 0x02001FC0, 0xCD3115CB},
    {0x02002404, "rt_fx_atan2_idx", false, 0x02002594, 0xAC4BF1AC},
    {0x020055B0, "rt_gx_send_mtx43", false, 0x020055D4, 0x5D65F243},
    {0x02008DF0, "rt_mem_fill16", true, 0x02008E08, 0xBDE7BF63},
    {0x02008E08, "rt_mem_copy16", true, 0x02008E24, 0x6CFB6B6E},
    {0x02008E24, "rt_mem_fill32", true, 0x02008E38, 0x95F68B9B},
    {0x02008E38, "rt_mem_copy32", true, 0x02008E50, 0x6911CE2B},
    {0x02008E50, "rt_gx_send32", false, 0x02008E68, 0xAAE34C25},
    {0x020A37F0, "rt_mem_copy8", true, 0x020A3814, 0x1432B8C2},
    {0x020A3BBC, "rt_tex_bind", false, 0x020A3C54, 0xA0707BEB},
    {0x020A8BA4, "rt_glyph_draw", false, 0x020A8D4C, 0x6F6C0696},
    {0x020A9E38, "rt_map_to_screen", false, 0x020A9EBC, 0xF3CD9141},
    {0x020A9EBC, "rt_map_scale", false, 0x020A9F08, 0x327A27CB},
    {0x021098AC, "rt_quad_draw", false, 0x021099F8, 0x173B43DE},
    {0x0210C28C, "rt_vec_dist_xy", false, 0x0210C2F4, 0x6A483159},
    {0x0210C2F4, "rt_vec_dist_xz", false, 0x0210C35C, 0x2A5711DA},
    {0x0210FDC4, "rt_mem_copy8", true, 0x0210FDE8, 0x1432B8C2},
    {0x02118234, "rt_oam_send", false, 0x02118430, 0x7A035FEA},
    {0x0211DE34, "rt_native_g3d_sbc", false, 0x0211DE4C, 0xFB6CE05E},
    {0x021205EC, "rt_native_g3d_geop", false, 0x02120604, 0xBB8171AB},
};

static const Native *native_for(const Image &img, A at)
{
    for (size_t i = 0; i < sizeof NATIVE / sizeof NATIVE[0]; i++) {
        unsigned crc;
        if (NATIVE[i].at == at) return img.crc(at, NATIVE[i].end, &crc) && crc == NATIVE[i].crc ? &NATIVE[i] : NULL;
    }
    return NULL;
}

/* ---- Flags (FuncGen::fuse_flags) ---- */

enum { F_N = 1, F_Z = 2, F_C = 4, F_V = 8, F_ALL = 15, F_KEPT = F_V };
static const int COND_READS[14] = {F_Z, F_Z, F_C, F_C, F_N, F_N, F_V, F_V, F_C | F_Z, F_C | F_Z, F_N | F_V, F_N | F_V,
                                   F_N | F_Z | F_V, F_N | F_Z | F_V};
static const char *const COND_SUB[14] = {"fa == fb", "fa != fb", "fa >= fb", "fa < fb", "(s32)(fa - fb) < 0",
                                         "(s32)(fa - fb) >= 0", "rt_subv(fa, fb)", "!rt_subv(fa, fb)", "fa > fb",
                                         "fa <= fb", "(s32)fa >= (s32)fb", "(s32)fa < (s32)fb", "(s32)fa > (s32)fb",
                                         "(s32)fa <= (s32)fb"};
static int cond_guard(int cond) { return cond == 8 || cond == 9 ? F_C : cond == 12 || cond == 13 ? F_N | F_V : 0; }
static const char *const FLAG_SETTERS[4] = {"rt_subs(", "rt_adds(", "rt_adcs(", "rt_sbcs("};
static const char *const FLAG_UNKNOWN[4] = {"rt_undefined(", "rt_missing_code(", "outside known code", "rt_context_jump("};
static const char *const RESUMES[3] = {"rt_check_irq(", "rt_mcr(", "rt_swi("};

static bool any_of(const std::string &s, const char *const *list, int n)
{
    for (int i = 0; i < n; i++)
        if (has(s, list[i])) return true;
    return false;
}

/* COND_LINE: the condition whose "if (...) {" this line is, or -1 */
static int cond_line(const std::string &ln)
{
    if (ln.size() < 7 || ln.compare(0, 4, "if (") != 0 || ln.compare(ln.size() - 3, 3, ") {") != 0) return -1;
    for (int i = 0; i < 14; i++)
        if (ln.compare(4, ln.size() - 7, COND[i]) == 0) return i;
    return -1;
}

/* RE_FLAG = c->(n|z|cf|v)\b( = (?!=))? : every match in ln, as (flag bit, assigned) */
struct FlagUse {
    int bit;
    bool assigned;
};
static void re_flag(const std::string &ln, std::vector<FlagUse> &out)
{
    static const char *const names[4] = {"n", "z", "cf", "v"};
    static const int bits[4] = {F_N, F_Z, F_C, F_V};
    size_t at = 0;
    out.clear();
    while ((at = ln.find("c->", at)) != std::string::npos) {
        size_t p = at + 3;
        int k;
        for (k = 0; k < 4; k++) {
            size_t n = strlen(names[k]);
            if (ln.compare(p, n, names[k]) == 0 && !(p + n < ln.size() && isword(ln[p + n]))) {
                p += n;
                break;
            }
        }
        if (k == 4) {
            at += 1; /* like the regex engine, continue at the next character */
            continue;
        }
        FlagUse u = {bits[k], false};
        if (ln.compare(p, 3, " = ") == 0 && !(p + 3 < ln.size() && ln[p + 3] == '=')) u.assigned = true, p += 3;
        out.push_back(u);
        at = p;
    }
}

/* RE_SUBS = \brt_subs\(c, ([^,()]+), ([^,()]+)\) */
struct SubsMatch {
    size_t start, end;
    std::string a, b;
};
static bool re_subs_at(const std::string &ln, size_t at, SubsMatch *m)
{
    static const char head[] = "rt_subs(c, ";
    size_t p, q;
    if (ln.compare(at, sizeof head - 1, head) != 0 || (at > 0 && isword(ln[at - 1]))) return false;
    p = at + sizeof head - 1;
    q = p;
    while (q < ln.size() && ln[q] != ',' && ln[q] != '(' && ln[q] != ')') q++;
    if (q == p || ln.compare(q, 2, ", ") != 0) return false;
    m->a = ln.substr(p, q - p);
    p = q + 2;
    q = p;
    while (q < ln.size() && ln[q] != ',' && ln[q] != '(' && ln[q] != ')') q++;
    if (q == p || q >= ln.size() || ln[q] != ')') return false;
    m->b = ln.substr(p, q - p);
    m->start = at;
    m->end = q + 1;
    return true;
}
/* The number of matches, and the first one. */
static int re_subs(const std::string &ln, SubsMatch *first)
{
    int n = 0;
    size_t at = 0;
    while ((at = ln.find("rt_subs(c, ", at)) != std::string::npos) {
        SubsMatch m;
        if (re_subs_at(ln, at, &m)) {
            if (n++ == 0 && first != NULL) *first = m;
            at = m.end;
        } else {
            at++;
        }
    }
    return n;
}

/* RE_NZ = c->n = (\w+) >> 31; c->z = \1 == 0; */
struct NzMatch {
    size_t start, end;
    std::string name;
};
static int re_nz(const std::string &ln, NzMatch *first)
{
    static const char head[] = "c->n = ";
    int n = 0;
    size_t at = 0;
    while ((at = ln.find(head, at)) != std::string::npos) {
        size_t p = at + sizeof head - 1, q = p;
        while (q < ln.size() && isword(ln[q])) q++;
        if (q > p) {
            std::string name = ln.substr(p, q - p);
            std::string rest = " >> 31; c->z = " + name + " == 0;";
            if (ln.compare(q, rest.size(), rest) == 0) {
                if (n++ == 0 && first != NULL) first->start = at, first->end = q + rest.size(), first->name = name;
                at = q + rest.size();
                continue;
            }
        }
        at++;
    }
    return n;
}

/* RE_CALLEE = \bR[79]_([0-9A-F]{8})\(c\)|\brt_call\(c, 0x([0-9A-F]{8})u\) : every match */
struct Callee {
    bool direct; /* group 1: a translated function by name */
    A addr;
};
static bool hex8(const std::string &s, size_t p, A *out)
{
    A v = 0;
    if (p + 8 > s.size()) return false;
    for (int i = 0; i < 8; i++) {
        char ch = s[p + i];
        if (ch >= '0' && ch <= '9') v = v * 16 + (ch - '0');
        else if (ch >= 'A' && ch <= 'F') v = v * 16 + (ch - 'A' + 10);
        else return false;
    }
    *out = v;
    return true;
}
static void re_callee(const std::string &s, std::vector<Callee> &out)
{
    size_t at = 0;
    out.clear();
    while (at < s.size()) {
        Callee m;
        if (s[at] == 'R' && !(at > 0 && isword(s[at - 1])) && at + 14 <= s.size() && (s[at + 1] == '7' || s[at + 1] == '9') &&
            s[at + 2] == '_' && hex8(s, at + 3, &m.addr) && s.compare(at + 11, 3, "(c)") == 0) {
            m.direct = true;
            out.push_back(m);
            at += 14;
        } else if (s[at] == 'r' && !(at > 0 && isword(s[at - 1])) && s.compare(at, 13, "rt_call(c, 0x") == 0 &&
                   hex8(s, at + 13, &m.addr) && s.compare(at + 21, 2, "u)") == 0) {
            m.direct = false;
            out.push_back(m);
            at += 23;
        } else {
            at++;
        }
    }
}

typedef unsigned long long Key; /* (cpu, address) */
static Key key(int cpu, A a) { return ((Key)cpu << 40) ^ (Key)(a & 0xFFFFFFFFFFll); }

struct Violation {
    bool entry;    /* "entry": the function reads flags it is entered with; else "ret" */
    int cpu;
    bool hasFn;    /* false for a "ret" after a call through a pointer */
    A fn, at;
    int flags;
};

struct Shape {
    char cpu;
    bool store;
    int mask;
    bool operator<(const Shape &o) const
    {
        if (cpu != o.cpu) return cpu < o.cpu;
        if (store != o.store) return !store; /* "ld" before "st" */
        return mask < o.mask;
    }
};

/* The script's module-level tables, for one translation. */
struct Globals {
    std::set<Shape> BLOCK_SHAPES;
    std::vector<Violation> FLAG_VIOLATIONS;
    std::set<Key> FLAG_RET;
    std::map<Key, int> FLAG_ENTRY;
    long FLAG_STATS[6];
    std::unordered_set<Key> V_IN, V_RET, V_TAKEN, V_THRU;
    std::set<std::pair<int, std::pair<A, A> > > V_TAIL; /* (cpu, (from, to)) */
    /* Hooks of the tv layer (armgen.py, HOST_HOOKS and PATCHES). PATCHES: (cpu, address) -> exits */
    std::unordered_set<Key> HOST_HOOKS;
    std::map<Key, std::vector<A> > PATCHES;
    /* Code that belongs to a function but lies outside it (game_data/variants.txt): (cpu, entry)
     * -> (at, size). Empty for the USA dump. */
    std::map<Key, std::vector<std::pair<A, A> > > EXTRA_CODE;
    bool V_ALL, V_IND_IN;
    Globals() : V_ALL(false), V_IND_IN(false) { memset(FLAG_STATS, 0, sizeof FLAG_STATS); }
};
static Globals *G;

struct FlagInfo {
    int cond, reads, kills, writes, soft, ikills;
};

static FlagInfo flag_info(const std::vector<std::string> &lines)
{
    FlagInfo fi = {-1, 0, 0, 0, 0, 0};
    std::vector<const std::string *> inner;
    std::vector<FlagUse> uses;
    bool carried = false, restores = false;
    int kills = 0;
    if (!lines.empty()) fi.cond = cond_line(lines[0]);
    if (fi.cond >= 0) {
        size_t k = 1;
        while (k < lines.size() && lines[k] != "}") k++;
        for (size_t i = 1; i < lines.size(); i++)
            if (i != k) inner.push_back(&lines[i]);
    } else {
        for (size_t i = 0; i < lines.size(); i++) inner.push_back(&lines[i]);
    }
    for (size_t i = 0; i < inner.size(); i++)
        if (has(*inner[i], "rt_restore_cpsr(")) restores = true;
    for (size_t i = 0; i < inner.size(); i++) {
        std::string ln = *inner[i];
        int w = 0;
        if (has(ln, "sc = c->cf;") || has(ln, "_c(c, ")) {
            carried = true;
            ln = replace_all(ln, "sc = c->cf;", "");
        }
        re_flag(ln, uses);
        for (size_t u = 0; u < uses.size(); u++) {
            if (uses[u].assigned) w |= uses[u].bit;
            else fi.reads |= uses[u].bit;
        }
        if (any_of(ln, FLAG_SETTERS, 4)) w |= F_ALL;
        if (has(ln, "rt_adcs(") || has(ln, "rt_sbcs(")) fi.reads |= F_C;
        if (any_of(ln, FLAG_UNKNOWN, 4) && !(restores && has(ln, "rt_context_jump("))) fi.reads |= F_ALL;
        if (has(ln, "rt_get_cpsr(")) fi.soft |= F_ALL;
        if (has(ln, "rt_set_cpsr(")) fi.writes |= F_ALL;
        if (has(ln, "rt_restore_cpsr(")) w |= F_ALL;
        fi.writes |= w;
        if (!has(ln, "if (")) kills |= w;
    }
    if (carried) kills &= ~F_C;
    fi.kills = fi.cond >= 0 ? 0 : kills;
    fi.ikills = kills;
    return fi;
}

/* block_helpers: the contents of rN_blk.h, the functions that span_load and span_store call */
static std::vector<std::string> block_helpers(char cpu)
{
    std::vector<std::string> protos, defs, out;
    for (std::set<Shape>::const_iterator s = G->BLOCK_SHAPES.begin(); s != G->BLOCK_SHAPES.end(); ++s) {
        std::vector<int> regs;
        std::string name, sig, fast, body;
        int mask = s->mask, n;
        if (s->cpu != cpu) continue;
        for (int r = 0; r < 16; r++)
            if (mask >> r & 1) regs.push_back(r);
        n = (int)regs.size();
        name = F("rt%c_%s_%04X", cpu, s->store ? "st" : "ld", mask);
        if (!s->store) {
            sig = F("%s %s(Cpu *c, u32 a)", mask >> 15 ? "u32" : "void", name.c_str());
            for (int k = 0; k < n; k++) {
                if (k) fast += " ";
                fast += regs[k] == 15 ? F("pc = mp[%d];", k) : F("c->r[%d] = mp[%d];", regs[k], k);
            }
            std::string slow = F("rt_ldm%c(c, a, 0x%Xu);", cpu, mask);
            if (mask >> 15)
                body = F("rt_w32 *mp; u32 pc; if ((mp = m%c_span(c, a, %d)) != 0) { %s } else pc = %s return pc;", cpu, 4 * n,
                         fast.c_str(), slow.c_str());
            else
                body = F("rt_w32 *mp; if ((mp = m%c_span(c, a, %d)) != 0) { %s } else %s", cpu, 4 * n, fast.c_str(),
                         slow.c_str());
        } else {
            sig = F("void %s(Cpu *c, u32 a%s)", name.c_str(), mask >> 15 ? ", u32 pc" : "");
            for (int k = 0; k < n; k++) {
                if (k) fast += " ";
                fast += F("mp[%d] = %s;", k, regs[k] == 15 ? "pc" : R(regs[k]).c_str());
            }
            body = F("rt_w32 *mp; if ((mp = m%c_span(c, a, %d)) != 0) { %s } else rt_stm%c(c, a, 0x%Xu, %s);", cpu, 4 * n,
                     fast.c_str(), cpu, mask, mask >> 15 ? "pc" : "0");
        }
        protos.push_back(sig + ";");
        defs.push_back("RT_BLK " + sig + " { " + body + " }");
    }
    std::string guard = F("R%c_BLK_H", cpu);
    out.push_back("#ifndef " + guard);
    out.push_back("#define " + guard);
    out.push_back("/* Block transfers (LDM, STM, PUSH, POP), a function a register list: armgen.py */");
    out.push_back("#if defined(RT_BLK_SHARED) && !defined(RT_BLK_DEFINE)");
    out.insert(out.end(), protos.begin(), protos.end());
    static const char *const mid[] = {"#else", "#ifdef RT_BLK_SHARED", "#define RT_BLK", "#else", "#define RT_BLK RT_INLINE",
                                      "#endif"};
    for (int i = 0; i < 6; i++) out.push_back(mid[i]);
    out.insert(out.end(), defs.begin(), defs.end());
    out.push_back("#undef RT_BLK");
    out.push_back("#endif");
    out.push_back("#endif");
    return out;
}

/* ---- FuncGen ---- */

struct Flow {
    bool fall;
    std::vector<A> targets;
    bool hasCall;
    A call;
    std::vector<A> lrtargets;
    Flow() : fall(true), hasCall(false), call(0) {}
};

struct Insn {
    int size;
    std::vector<std::string> lines;
    Flow flow;
};

typedef std::vector<std::string> Lines;

static bool in_list(const std::vector<A> &v, A x) { return std::find(v.begin(), v.end(), x) != v.end(); }

struct FuncGen {
    int cpu;
    std::string m;
    Image *img;
    const std::unordered_set<A> *entries;
    A start;
    bool thumb;
    bool hasEnd;
    A end;
    std::vector<std::pair<A, A> > extra; /* code of this function outside [start, end) */
    std::map<A, Insn> insns;
    std::set<A> labels;
    std::vector<std::string> problems;
    std::vector<std::pair<A, bool> > unknown_calls;

    FuncGen(int cpu_, Image *img_, const std::unordered_set<A> *entries_, A start_, bool thumb_, bool hasEnd_ = false, A end_ = 0)
        : cpu(cpu_), m(F("m%d", cpu_)), img(img_), entries(entries_), start(start_), thumb(thumb_), hasEnd(hasEnd_), end(end_)
    {
        labels.insert(start);
        std::map<Key, std::vector<std::pair<A, A> > >::const_iterator x = G->EXTRA_CODE.find(key(cpu, start));
        if (x != G->EXTRA_CODE.end()) extra = x->second;
    }

    std::string name_of(A t) const { return F("R%d_", cpu) + X8(t); }
    std::string invoke(A t) const { return name_of(t) + "(c)"; }
    bool is_entry(A t) const { return entries->count(t) != 0; }
    bool in_extra(A t) const
    {
        for (size_t i = 0; i < extra.size(); i++)
            if (extra[i].first <= t && t < extra[i].first + extra[i].second) return true;
        return false;
    }
    bool local(A t) const
    {
        if (t == start) return true;
        if (is_entry(t)) return false;
        if (hasEnd) return (start <= t && t < end) || in_extra(t);
        return true;
    }
    std::string reg(int n, A pc) const { return n == 15 ? hx(pc) : R(n); }
    const char *mc() const { return m.c_str(); }

    void branch(A a, A t, Lines &out, Flow &flow)
    {
        t &= ~1ll;
        if (local(t)) {
            if (t <= a) out.push_back("if (c->budget <= 0 && (np = rt_service(c, " + hx(t) + ")) != 0) goto dyn;");
            out.push_back("goto L_" + X8(t) + ";");
            flow.targets.push_back(t);
        } else if (is_entry(t)) {
            out.push_back("np = " + invoke(t) + "; goto dyn;");
        } else {
            out.push_back("np = " + hx(t) + "; goto dyn; /* jump outside known code */");
            problems.push_back(X8(a) + ": branch to unknown " + X8(t));
        }
    }

    void call(A a, A t, A ret, Lines &out, Flow &flow, bool thumb_target)
    {
        t &= ~1ll;
        out.push_back("c->r[14] = " + hx(ret) + ";");
        if (is_entry(t)) {
            out.push_back("np = " + invoke(t) + "; if (np != " + hx(ret & ~1ll) + ") goto dyn;");
            flow.hasCall = true;
            flow.call = t;
        } else {
            out.push_back("np = rt_call(c, " + hx(t) + "); if (np != " + hx(ret & ~1ll) + ") goto dyn;");
            problems.push_back(X8(a) + ": call to unknown " + X8(t));
            unknown_calls.push_back(std::make_pair(t, thumb_target));
        }
        flow.lrtargets.push_back(ret & ~1ll);
    }

    void pc_write(const std::string &val, Lines &out, bool xret = false)
    {
        if (xret) out.push_back("np = rt_context_jump(c, (" + val + ") & ~1u); goto dyn;");
        else out.push_back("np = (" + val + ") & ~1u; goto dyn;");
    }

    /* ---------------------------------------------------------------- ARM */
    /* Operand 2 of a data-processing instruction: the expression. carry is "" if there is none. */
    std::string shifter(A a, unsigned w, bool need_carry, Lines &out, std::string &carry, bool &hasCarry)
    {
        hasCarry = true;
        if (w & (1u << 25)) {
            unsigned imm = w & 0xFF;
            int rot = ((w >> 8) & 0xF) * 2;
            unsigned v = ror32(imm, rot);
            if (rot) carry = F("%u", v >> 31);
            else hasCarry = false;
            return hx(v);
        }
        int rm = w & 0xF, typ = (w >> 5) & 3;
        if (w & 0x10) {
            static const char *const fns[4] = {"rt_lsl", "rt_lsr", "rt_asr", "rt_ror"};
            int rs = (w >> 8) & 0xF;
            std::string rmv = rm == 15 ? hx(a + 12) : R(rm);
            std::string amt = F("(c->r[%d] & 0xFF)", rs);
            if (need_carry) {
                out.push_back(F("t1 = %s_c(c, %s, %s, &sc);", fns[typ], rmv.c_str(), amt.c_str()));
                carry = "sc";
                return "t1";
            }
            out.push_back(F("t1 = %s(%s, %s);", fns[typ], rmv.c_str(), amt.c_str()));
            hasCarry = false;
            return "t1";
        }
        int amt = (w >> 7) & 0x1F;
        std::string rmv = reg(rm, a + 8);
        const char *r = rmv.c_str();
        if (typ == 0) {
            if (amt == 0) {
                hasCarry = false;
                return rmv;
            }
            carry = F("((%s >> %d) & 1)", r, 32 - amt);
            return F("(%s << %d)", r, amt);
        }
        if (typ == 1) {
            if (amt == 0) {
                carry = F("(%s >> 31)", r);
                return "0u";
            }
            carry = F("((%s >> %d) & 1)", r, amt - 1);
            return F("(%s >> %d)", r, amt);
        }
        if (typ == 2) {
            if (amt == 0) {
                carry = F("(%s >> 31)", r);
                return F("(u32)((s32)%s >> 31)", r);
            }
            carry = F("((%s >> %d) & 1)", r, amt - 1);
            return F("(u32)((s32)%s >> %d)", r, amt);
        }
        if (amt == 0) {
            carry = F("(%s & 1)", r);
            return F("((c->cf << 31) | (%s >> 1))", r);
        }
        carry = F("((%s >> %d) & 1)", r, amt - 1);
        return F("rt_rorv(%s, %d)", r, amt);
    }

    void arm_dp(A a, unsigned w, Lines &out, Flow &flow)
    {
        int op = (w >> 21) & 0xF, s = (w >> 20) & 1, rn = (w >> 16) & 0xF, rd = (w >> 12) & 0xF;
        bool logical = op == 0 || op == 1 || op == 8 || op == 9 || op >= 12;
        bool need_carry = s && logical && rd != 15;
        bool regshift = !(w & (1u << 25)) && (w & 0x10);
        std::string carry, op2;
        bool hasCarry;
        const char *res = NULL;
        out.push_back("t0 = " + (op == 13 || op == 15 ? std::string("0") : rn == 15 ? hx(a + (regshift ? 12 : 8)) : R(rn)) + ";");
        op2 = shifter(a, w, need_carry, out, carry, hasCarry);
        out.push_back("t2 = " + op2 + ";");
        if (need_carry && hasCarry) out.push_back(carry != "sc" ? "sc = " + carry + ";" : std::string());
        bool fs = s && rd != 15;
        switch (op) {
        case 0: res = "t0 & t2"; break;
        case 1: res = "t0 ^ t2"; break;
        case 2: res = fs ? "rt_subs(c, t0, t2)" : "t0 - t2"; break;
        case 3: res = fs ? "rt_subs(c, t2, t0)" : "t2 - t0"; break;
        case 4: res = fs ? "rt_adds(c, t0, t2)" : "t0 + t2"; break;
        case 5: res = fs ? "rt_adcs(c, t0, t2)" : "t0 + t2 + c->cf"; break;
        case 6: res = fs ? "rt_sbcs(c, t0, t2)" : "t0 - t2 - !c->cf"; break;
        case 7: res = fs ? "rt_sbcs(c, t2, t0)" : "t2 - t0 - !c->cf"; break;
        case 8: res = "t0 & t2"; break;
        case 9: res = "t0 ^ t2"; break;
        case 10: res = "rt_subs(c, t0, t2)"; break;
        case 11: res = "rt_adds(c, t0, t2)"; break;
        case 12: res = "t0 | t2"; break;
        case 13: res = "t2"; break;
        case 14: res = "t0 & ~t2"; break;
        default: res = "~t2"; break;
        }
        out.push_back(std::string("t3 = ") + res + ";");
        if (s && logical) {
            out.push_back("c->n = t3 >> 31; c->z = t3 == 0;");
            if (need_carry && hasCarry) out.push_back("c->cf = sc;");
        }
        if (op >= 8 && op <= 11) {
            if (!s) problems.push_back(X8(a) + ": test op without S");
            return;
        }
        if (rd == 15) {
            if (s) {
                out.push_back("rt_restore_cpsr(c);");
                pc_write("t3", out, true);
            } else {
                pc_write("t3", out);
            }
            flow.fall = false;
            if (op == 4 && rn == 15) jump_table(a, w, flow);
            else if (!s) problems.push_back(X8(a) + ": computed jump (data-processing)");
        } else {
            out.push_back(F("c->r[%d] = t3;", rd));
            if (rd == 14 && op == 13 && (w & (1u << 25)) == 0 && (w & 0xF) == 15 && (w & 0xFF0) == 0)
                flow.lrtargets.push_back(a + 8);
            if (rd == 14 && (op == 2 || op == 4) && rn == 15 && (w & (1u << 25))) {
                A v = ror32(w & 0xFF, ((w >> 8) & 0xF) * 2);
                flow.lrtargets.push_back((a + 8 + (op == 4 ? v : -v)) & 0xFFFFFFFFll);
            }
        }
    }

    bool find_cmp(A a, int reg, A *out, int back = 8)
    {
        for (int k = 1; k <= back; k++) {
            unsigned p;
            if (!img->u32(a - 4 * k, &p)) return false;
            if ((p & 0x0FF0F000) == 0x03500000 && (int)((p >> 16) & 0xF) == reg) {
                *out = ror32(p & 0xFF, ((p >> 8) & 0xF) * 2);
                return true;
            }
        }
        return false;
    }

    bool subs_bound(A a, int reg, A *out, int back = 8)
    {
        for (int k = 1; k <= back; k++) {
            unsigned p;
            if (!img->u32(a - 4 * k, &p)) return false;
            if ((p & 0x0FF0F000) == (0x02500000u | ((unsigned)reg << 12)) && (p & 0x0FF00000) == 0x02500000) {
                int src = (p >> 16) & 0xF;
                A kk = ror32(p & 0xFF, ((p >> 8) & 0xF) * 2), mm;
                if (!find_cmp(a - 4 * k, src, &mm)) return false;
                *out = mm - kk;
                return true;
            }
        }
        return false;
    }

    void jump_table(A a, unsigned w, Flow &flow)
    {
        int rm = w & 0xF, shift = (w >> 7) & 0x1F, typ = (w >> 5) & 3;
        if ((w & (1u << 25)) || (w & 0x10) || typ != 0) {
            problems.push_back(X8(a) + ": unrecognised computed jump");
            return;
        }
        if (shift == 2) {
            unsigned prev;
            if (img->u32(a - 4, &prev) && (prev & 0x0FE00FF0) == 0x00800080 && (int)(prev & 0xF) == rm &&
                (int)((prev >> 16) & 0xF) == rm && (int)((prev >> 12) & 0xF) == rm) {
                for (int k = 0; k <= 32 && (!hasEnd || a + 8 + 12 * k < end); k++) flow.targets.push_back(a + 8 + 12 * k);
                flow.fall = false;
                return;
            }
            A nc, n = 0;
            bool hasNc = find_cmp(a, rm, &nc);
            for (;;) {
                unsigned t;
                if (!img->u32(a + 8 + 4 * n, &t) || (t & 0xFF000000) != 0xEA000000) break;
                if (hasEnd && a + 8 + 4 * n >= end) break;
                n++;
            }
            if (hasNc && nc + 1 > n) n = nc + 1;
            if (n) {
                for (A i = 0; i < n; i++) flow.targets.push_back(a + 8 + 4 * i);
                flow.targets.push_back(a + 4);
                flow.fall = true;
                return;
            }
        }
        if (shift == 0) {
            unsigned p1, p2;
            if (img->u32(a - 4, &p1) && img->u32(a - 8, &p2) && (p1 & 0x0FF00FFF) == 0x01D000B4 &&
                (p2 & 0x0FFF0FF0) == 0x008F0080) {
                A n;
                bool hasN = find_cmp(a - 8, p2 & 0xF, &n);
                if (!hasN) hasN = subs_bound(a - 8, p2 & 0xF, &n);
                if (hasN) {
                    for (A i = 0; i < n + 1; i++) {
                        unsigned hw = 0;
                        img->u16(a + 4 + 2 * i, &hw);
                        flow.targets.push_back(a + 8 + hw);
                    }
                    flow.fall = false;
                    return;
                }
            }
        }
        problems.push_back(X8(a) + ": unrecognised computed jump");
    }

    void arm_ldst(A a, unsigned w, Lines &out, Flow &flow)
    {
        int i = (w >> 25) & 1, p = (w >> 24) & 1, u = (w >> 23) & 1, b = (w >> 22) & 1, wb = (w >> 21) & 1, l = (w >> 20) & 1;
        int rn = (w >> 16) & 0xF, rd = (w >> 12) & 0xF;
        A off = 0;
        std::string offe;
        if (!i) {
            off = w & 0xFFF;
            offe = hx(off);
        } else {
            int rm = w & 0xF, typ = (w >> 5) & 3, amt = (w >> 7) & 0x1F;
            std::string rmv = R(rm);
            const char *r = rmv.c_str();
            if (typ == 0) offe = amt ? F("(%s << %d)", r, amt) : rmv;
            else if (typ == 1) offe = amt ? F("(%s >> %d)", r, amt) : std::string("0u");
            else if (typ == 2) offe = F("(u32)((s32)%s >> %d)", r, amt ? amt : 31);
            else offe = amt ? F("rt_rorv(%s, %d)", r, amt) : F("((c->cf << 31) | (%s >> 1))", r);
        }
        const char *sign = u ? "+" : "-";
        if (rn == 15 && !i && l && !(wb || !p)) {
            A addr = (a + 8 + (u ? off : -off)) & 0xFFFFFFFFll;
            unsigned v;
            if (!b && img->u32(addr, &v) && rd != 15) {
                out.push_back(F("c->r[%d] = %s; /* =%s */", rd, hx(v).c_str(), X8(addr).c_str()));
                if (rd == 14) flow.lrtargets.push_back((A)v & ~1ll);
                return;
            }
            out.push_back("t0 = " + hx(addr) + ";");
        } else {
            out.push_back("t0 = " + (rn == 15 ? hx(a + 8) : R(rn)) + ";");
        }
        if (p) out.push_back(F("t0 = t0 %s %s;", sign, offe.c_str()));
        if (l) {
            bool aligned = rn == 13 && (!p || (!i && off % 4 == 0));
            out.push_back(F("t3 = %s_rd%s(c, t0);", mc(), b ? "8" : aligned ? "32" : "32r"));
        } else {
            out.push_back(F("%s_wr%s(c, t0, %s);", mc(), b ? "8" : "32", (rd == 15 ? hx(a + 12) : R(rd)).c_str()));
        }
        if (!p) out.push_back(F("c->r[%d] = t0 %s %s;", rn, sign, offe.c_str()));
        else if (wb) out.push_back(F("c->r[%d] = t0;", rn));
        if (l) {
            if (rd == 15) {
                pc_write("t3", out);
                flow.fall = false;
            } else {
                out.push_back(F("c->r[%d] = t3;", rd));
            }
        }
    }

    void arm_ldst_h(A a, unsigned w, Lines &out, Flow &flow)
    {
        int p = (w >> 24) & 1, u = (w >> 23) & 1, imm = (w >> 22) & 1, wb = (w >> 21) & 1, l = (w >> 20) & 1;
        int rn = (w >> 16) & 0xF, rd = (w >> 12) & 0xF, sh = (w >> 5) & 3;
        std::string offe = imm ? hx(((w >> 4) & 0xF0) | (w & 0xF)) : R(w & 0xF);
        const char *sign = u ? "+" : "-";
        (void)flow;
        if (rn == 15 && imm && l && p && !wb && sh != 0) {
            A off = ((w >> 4) & 0xF0) | (w & 0xF);
            out.push_back("t0 = " + hx((a + 8 + (u ? off : -off)) & 0xFFFFFFFFll) + ";");
        } else {
            out.push_back("t0 = " + (rn == 15 ? hx(a + 8) : R(rn)) + ";");
            if (p) out.push_back(F("t0 = t0 %s %s;", sign, offe.c_str()));
        }
        if (l) out.push_back(F("t3 = %s_%s(c, t0);", mc(), sh == 1 ? "rd16u" : sh == 2 ? "rd8s" : "rd16s"));
        else if (sh == 1) out.push_back(F("%s_wr16(c, t0, (u16)c->r[%d]);", mc(), rd));
        else if (sh == 2) out.push_back(F("t3 = %s_rd32(c, t0); t2 = %s_rd32(c, t0 + 4);", mc(), mc()));
        else out.push_back(F("%s_wr32(c, t0, c->r[%d]); %s_wr32(c, t0 + 4, c->r[%d]);", mc(), rd, mc(), rd + 1));
        if (!p) out.push_back(F("c->r[%d] = t0 %s %s;", rn, sign, offe.c_str()));
        else if (wb) out.push_back(F("c->r[%d] = t0;", rn));
        if (l) out.push_back(F("c->r[%d] = t3;", rd));
        else if (sh == 2) out.push_back(F("c->r[%d] = t3; c->r[%d] = t2;", rd, rd + 1));
    }

    /* regs: the registers stored, ascending. pc: the expression stored for register 15. */
    void span_store(Lines &out, const char *base, const std::vector<int> &regs, const std::string &pc)
    {
        int mask = 0;
        std::string pcv;
        for (size_t i = 0; i < regs.size(); i++) {
            mask += 1 << regs[i];
            if (regs[i] == 15) pcv = ", " + pc;
        }
        Shape s = {m[1], true, mask};
        G->BLOCK_SHAPES.insert(s);
        out.push_back(F("rt%c_st_%04X(c, %s%s);", m[1], mask, base, pcv.c_str()));
    }

    void span_load(Lines &out, const char *base, const std::vector<int> &regs)
    {
        int mask = 0;
        for (size_t i = 0; i < regs.size(); i++) mask += 1 << regs[i];
        Shape s = {m[1], false, mask};
        G->BLOCK_SHAPES.insert(s);
        out.push_back(F("%srt%c_ld_%04X(c, %s);", mask >> 15 & 1 ? "t3 = " : "", m[1], mask, base));
    }

    void arm_ldm(A a, unsigned w, Lines &out, Flow &flow)
    {
        int p = (w >> 24) & 1, u = (w >> 23) & 1, s = (w >> 22) & 1, wb = (w >> 21) & 1, l = (w >> 20) & 1;
        int rn = (w >> 16) & 0xF, rl = w & 0xFFFF, n;
        std::vector<int> regs;
        std::string startx, final;
        for (int i = 0; i < 16; i++)
            if (rl >> i & 1) regs.push_back(i);
        n = (int)regs.size();
        if (n == 0) {
            problems.push_back(X8(a) + ": empty register list");
            return;
        }
        out.push_back(F("t0 = c->r[%d];", rn));
        if (u) {
            startx = p ? "t0 + 4" : "t0";
            final = F("t0 + %d", 4 * n);
        } else {
            startx = p ? F("t0 - %d", 4 * n) : F("t0 - %d", 4 * n - 4);
            final = F("t0 - %d", 4 * n);
        }
        out.push_back("t1 = " + startx + ";");
        bool pcIn = (rl >> 15) & 1;
        bool user = s && !(l && pcIn);
        bool span = !user && n >= 2;
        if (!l && span) {
            span_store(out, "t1", regs, hx(a + 12));
            if (wb) out.push_back(F("c->r[%d] = %s;", rn, final.c_str()));
            return;
        }
        if (!l) {
            for (int k = 0; k < n; k++) {
                int r = regs[k];
                std::string v = r == 15 ? hx(a + 12) : (user && r >= 8) ? F("rt_user_reg(c, %d)", r) : R(r);
                out.push_back(F("%s_wr32(c, t1 + %d, %s);", mc(), 4 * k, v.c_str()));
            }
            if (wb) out.push_back(F("c->r[%d] = %s;", rn, final.c_str()));
            return;
        }
        if (wb) out.push_back(F("c->r[%d] = %s;", rn, final.c_str()));
        if (user) out.push_back("rt_user_bank_load_begin(c);");
        if (span) span_load(out, "t1", regs);
        for (int k = 0; !span && k < n; k++) {
            int r = regs[k];
            if (r == 15) out.push_back(F("t3 = %s_rd32(c, t1 + %d);", mc(), 4 * k));
            else if (user && r >= 8) out.push_back(F("rt_set_user_reg(c, %d, %s_rd32(c, t1 + %d));", r, mc(), 4 * k));
            else out.push_back(F("c->r[%d] = %s_rd32(c, t1 + %d);", r, mc(), 4 * k));
        }
        if (pcIn) {
            if (s) {
                out.push_back("rt_restore_cpsr(c);");
                pc_write("t3", out, true);
            } else {
                pc_write("t3", out);
            }
            flow.fall = false;
        }
    }

    bool arm_misc(A a, unsigned w, Lines &out, Flow &flow)
    {
        if ((w & 0x0FFFFFF0) == 0x012FFF10) {
            pc_write(R(w & 0xF), out);
            flow.fall = false;
            return true;
        }
        if ((w & 0x0FFFFFF0) == 0x012FFF30) {
            out.push_back(F("t0 = c->r[%d]; c->r[14] = %s;", w & 0xF, hx(a + 4).c_str()));
            out.push_back("np = rt_call(c, t0 & ~1u); if (np != " + hx(a + 4) + ") goto dyn;");
            flow.lrtargets.push_back(a + 4);
            return true;
        }
        if ((w & 0x0FFF0FF0) == 0x016F0F10) {
            out.push_back(F("c->r[%d] = rt_clz(c->r[%d]);", (w >> 12) & 0xF, w & 0xF));
            return true;
        }
        if ((w & 0x0FBF0FFF) == 0x010F0000) {
            out.push_back(F("c->r[%d] = %s;", (w >> 12) & 0xF, w & (1u << 22) ? "rt_get_spsr(c)" : "rt_get_cpsr(c)"));
            return true;
        }
        if ((w & 0x0FB0FFF0) == 0x0120F000 || (w & 0x0FB0F000) == 0x0320F000) {
            std::string v = w & (1u << 25) ? hx(ror32(w & 0xFF, ((w >> 8) & 0xF) * 2)) : R(w & 0xF);
            int fm = (w >> 16) & 0xF;
            unsigned mask = 0;
            for (int i = 0; i < 4; i++)
                if (fm >> i & 1) mask |= 0xFFu << (8 * i);
            if (w & (1u << 22)) {
                out.push_back("rt_set_spsr(c, " + v + ", " + hx(mask) + ");");
            } else {
                out.push_back("rt_set_cpsr(c, " + v + ", " + hx(mask) + ");");
                if (fm & 1) {
                    out.push_back("if ((np = rt_check_irq(c, " + hx(a + 4) + ")) != 0) goto dyn;");
                    flow.lrtargets.push_back(a + 4);
                }
            }
            return true;
        }
        if ((w & 0x0FC000F0) == 0x00000090) {
            int acc = (w >> 21) & 1, s = (w >> 20) & 1, rd = (w >> 16) & 0xF, rn = (w >> 12) & 0xF, rs = (w >> 8) & 0xF, rm = w & 0xF;
            std::string e = F("c->r[%d] * c->r[%d]", rm, rs) + (acc ? F(" + c->r[%d]", rn) : std::string());
            out.push_back(F("t3 = %s; c->r[%d] = t3;", e.c_str(), rd));
            if (s) out.push_back("c->n = t3 >> 31; c->z = t3 == 0;");
            return true;
        }
        if ((w & 0x0F8000F0) == 0x00800090) {
            int sgn = (w >> 22) & 1, acc = (w >> 21) & 1, s = (w >> 20) & 1, hi = (w >> 16) & 0xF, lo = (w >> 12) & 0xF;
            int rs = (w >> 8) & 0xF, rm = w & 0xF;
            if (sgn) out.push_back(F("t64 = (u64)((s64)(s32)c->r[%d] * (s64)(s32)c->r[%d]);", rm, rs));
            else out.push_back(F("t64 = (u64)c->r[%d] * (u64)c->r[%d];", rm, rs));
            if (acc) out.push_back(F("t64 += ((u64)c->r[%d] << 32) | c->r[%d];", hi, lo));
            out.push_back(F("c->r[%d] = (u32)t64; c->r[%d] = (u32)(t64 >> 32);", lo, hi));
            if (s) out.push_back("c->n = (u32)(t64 >> 63); c->z = t64 == 0;");
            return true;
        }
        if ((w & 0x0FB00FF0) == 0x01000090) {
            int b = (w >> 22) & 1, rn = (w >> 16) & 0xF, rd = (w >> 12) & 0xF, rm = w & 0xF;
            if (b)
                out.push_back(F("t0 = c->r[%d]; t3 = %s_rd8(c, t0); %s_wr8(c, t0, c->r[%d]); c->r[%d] = t3;", rn, mc(), mc(), rm, rd));
            else
                out.push_back(
                    F("t0 = c->r[%d]; t3 = %s_rd32r(c, t0); %s_wr32(c, t0, c->r[%d]); c->r[%d] = t3;", rn, mc(), mc(), rm, rd));
            return true;
        }
        if ((w & 0x0F900FF0) == 0x01000050) {
            static const char *const fns[4] = {"rt_qadd", "rt_qsub", "rt_qdadd", "rt_qdsub"};
            int op = (w >> 21) & 3, rn = (w >> 16) & 0xF, rd = (w >> 12) & 0xF, rm = w & 0xF;
            out.push_back(F("c->r[%d] = %s(c, c->r[%d], c->r[%d]);", rd, fns[op], rm, rn));
            return true;
        }
        if ((w & 0x0F900090) == 0x01000080) {
            int op = (w >> 21) & 3, rd = (w >> 16) & 0xF, rn = (w >> 12) & 0xF, rs = (w >> 8) & 0xF, rm = w & 0xF;
            int x = (w >> 5) & 1, y = (w >> 6) & 1;
            std::string hm = F("(s32)(s16)(c->r[%d] >> %d)", rm, x ? 16 : 0);
            std::string hs = F("(s32)(s16)(c->r[%d] >> %d)", rs, y ? 16 : 0);
            if (op == 0) {
                out.push_back(F("c->r[%d] = rt_qacc(c, (u32)(%s * %s), c->r[%d]);", rd, hm.c_str(), hs.c_str(), rn));
            } else if (op == 1) {
                std::string hs1 = F("(s64)(s16)(c->r[%d] >> %d)", rs, y ? 16 : 0);
                std::string prod = F("(u32)(((s64)(s32)c->r[%d] * %s) >> 16)", rm, hs1.c_str());
                if (x) out.push_back(F("c->r[%d] = %s;", rd, prod.c_str()));
                else out.push_back(F("c->r[%d] = rt_qacc(c, %s, c->r[%d]);", rd, prod.c_str(), rn));
            } else if (op == 2) {
                out.push_back(F("t64 = (((u64)c->r[%d] << 32) | c->r[%d]) + (u64)(s64)(%s * %s);", rd, rn, hm.c_str(), hs.c_str()));
                out.push_back(F("c->r[%d] = (u32)t64; c->r[%d] = (u32)(t64 >> 32);", rn, rd));
            } else {
                out.push_back(F("c->r[%d] = (u32)(%s * %s);", rd, hm.c_str(), hs.c_str()));
            }
            return true;
        }
        return false;
    }

    void arm(A a, unsigned w, Insn &r)
    {
        Lines &out = r.lines;
        Flow &flow = r.flow;
        int cond = w >> 28;
        r.size = 4;
        if (cond == 0xF) {
            if ((w & 0x0E000000) == 0x0A000000) {
                A off = (A)((w & 0xFFFFFF) ^ 0x800000) - 0x800000;
                call(a, a + 8 + off * 4 + ((w >> 24) & 1) * 2, a + 4, out, flow, true);
                return;
            }
            if ((w & 0x0D70F000) == 0x0550F000) {
                out.push_back("/* pld */");
                return;
            }
            out.push_back("rt_undefined(c, " + hx(a) + ");");
            problems.push_back(X8(a) + F(": undefined %08X", w));
            return;
        }
        Lines body;
        int t = (w >> 25) & 7;
        if (t == 5) {
            A off = (A)((w & 0xFFFFFF) ^ 0x800000) - 0x800000;
            A tgt = (a + 8 + off * 4) & 0xFFFFFFFFll;
            if (w & (1u << 24)) {
                call(a, tgt, a + 4, body, flow, thumb);
            } else {
                branch(a, tgt, body, flow);
                flow.fall = false;
            }
        } else if (t <= 1 && arm_misc(a, w, body, flow)) {
        } else if (t == 0 && (w & 0x90) == 0x90 && (w & 0x60)) {
            arm_ldst_h(a, w, body, flow);
        } else if (t <= 1) {
            arm_dp(a, w, body, flow);
        } else if (t == 2 || t == 3) {
            if (t == 3 && (w & 0x10)) {
                body.push_back("rt_undefined(c, " + hx(a) + ");");
                problems.push_back(X8(a) + F(": undefined media op %08X", w));
            } else {
                arm_ldst(a, w, body, flow);
            }
        } else if (t == 4) {
            arm_ldm(a, w, body, flow);
        } else if (t == 7) {
            if (w & (1u << 24)) {
                body.push_back("if ((np = rt_swi(c, " + hx((w >> 16) & 0xFF) + ", " + hx(a + 4) + ")) != 0) goto dyn;");
                flow.lrtargets.push_back(a + 4);
            } else if ((w & 0x0F000010) == 0x0E000010) {
                int cp = (w >> 8) & 0xF, op1 = (w >> 21) & 7, crn = (w >> 16) & 0xF, rd = (w >> 12) & 0xF, op2 = (w >> 5) & 7;
                int crm = w & 0xF;
                if (w & (1u << 20)) {
                    body.push_back(F("t3 = rt_mrc(c, %d, %d, %d, %d, %d);", cp, op1, crn, crm, op2));
                    if (rd != 15) body.push_back(F("c->r[%d] = t3;", rd));
                    else body.push_back("c->n = t3 >> 31; c->z = (t3 >> 30) & 1; c->cf = (t3 >> 29) & 1; c->v = (t3 >> 28) & 1;");
                } else {
                    body.push_back(F("if ((np = rt_mcr(c, %d, %d, %d, %d, %d, c->r[%d], %s)) != 0) goto dyn;", cp, op1, crn, crm,
                                     op2, rd, hx(a + 4).c_str()));
                    flow.lrtargets.push_back(a + 4);
                }
            } else {
                body.push_back(F("/* coprocessor op %08X ignored */", w));
            }
        } else {
            body.push_back(F("/* coprocessor transfer %08X ignored */", w));
        }
        if (cond != 0xE) {
            out.push_back(std::string("if (") + COND[cond] + ") {");
            for (size_t i = 0; i < body.size(); i++) out.push_back("    " + body[i]);
            out.push_back("}");
            flow.fall = true;
        } else {
            out.insert(out.end(), body.begin(), body.end());
        }
    }

    /* ---------------------------------------------------------------- Thumb */
    void thumb_insn(A a, unsigned h, Insn &r)
    {
        Lines &out = r.lines;
        Flow &flow = r.flow;
        const char *mm = mc();
        int top = h >> 11;
        r.size = 2;
        if (top <= 2) {
            int off = (h >> 6) & 0x1F, rs = (h >> 3) & 7, rd = h & 7;
            if (top == 0) {
                if (off == 0) out.push_back(F("t3 = c->r[%d];", rs));
                else out.push_back(F("c->cf = (c->r[%d] >> %d) & 1; t3 = c->r[%d] << %d;", rs, 32 - off, rs, off));
            } else if (top == 1) {
                if (off == 0) out.push_back(F("c->cf = c->r[%d] >> 31; t3 = 0;", rs));
                else out.push_back(F("c->cf = (c->r[%d] >> %d) & 1; t3 = c->r[%d] >> %d;", rs, off - 1, rs, off));
            } else {
                if (off == 0) out.push_back(F("c->cf = c->r[%d] >> 31; t3 = (u32)((s32)c->r[%d] >> 31);", rs, rs));
                else out.push_back(F("c->cf = (c->r[%d] >> %d) & 1; t3 = (u32)((s32)c->r[%d] >> %d);", rs, off - 1, rs, off));
            }
            out.push_back(F("c->r[%d] = t3; c->n = t3 >> 31; c->z = t3 == 0;", rd));
        } else if (top == 3) {
            int i = (h >> 10) & 1, sub = (h >> 9) & 1, rn = (h >> 6) & 7, rs = (h >> 3) & 7, rd = h & 7;
            std::string v = i ? F("%du", rn) : R(rn);
            out.push_back(F("c->r[%d] = rt_%s(c, c->r[%d], %s);", rd, sub ? "subs" : "adds", rs, v.c_str()));
        } else if (top <= 7) {
            int op = top - 4, rd = (h >> 8) & 7, imm = h & 0xFF;
            if (op == 0) out.push_back(F("c->r[%d] = %du; c->n = 0; c->z = %d;", rd, imm, imm == 0));
            else if (op == 1) out.push_back(F("rt_subs(c, c->r[%d], %du);", rd, imm));
            else if (op == 2) out.push_back(F("c->r[%d] = rt_adds(c, c->r[%d], %du);", rd, rd, imm));
            else out.push_back(F("c->r[%d] = rt_subs(c, c->r[%d], %du);", rd, rd, imm));
        } else if (top == 8) {
            if (((h >> 10) & 1) == 0) {
                int op = (h >> 6) & 0xF, rs = (h >> 3) & 7, rd = h & 7;
                std::string ds = R(rd), ss = R(rs);
                const char *d = ds.c_str(), *s_ = ss.c_str();
                const char *nz = "c->n = t3 >> 31; c->z = t3 == 0;";
                static const char *const sh[8] = {NULL, NULL, "lsl", "lsr", "asr", NULL, NULL, "ror"};
                if (op == 0) out.push_back(F("t3 = %s & %s; %s = t3; %s", d, s_, d, nz));
                else if (op == 1) out.push_back(F("t3 = %s ^ %s; %s = t3; %s", d, s_, d, nz));
                else if (op == 2 || op == 3 || op == 4 || op == 7)
                    out.push_back(F("t3 = rt_%s_c(c, %s, %s & 0xFF, &sc); if (%s & 0xFF) c->cf = sc; %s = t3; %s", sh[op], d, s_, s_,
                                    d, nz));
                else if (op == 5) out.push_back(F("%s = rt_adcs(c, %s, %s);", d, d, s_));
                else if (op == 6) out.push_back(F("%s = rt_sbcs(c, %s, %s);", d, d, s_));
                else if (op == 8) out.push_back(F("t3 = %s & %s; %s", d, s_, nz));
                else if (op == 9) out.push_back(F("%s = rt_subs(c, 0, %s);", d, s_));
                else if (op == 10) out.push_back(F("rt_subs(c, %s, %s);", d, s_));
                else if (op == 11) out.push_back(F("rt_adds(c, %s, %s);", d, s_));
                else if (op == 12) out.push_back(F("t3 = %s | %s; %s = t3; %s", d, s_, d, nz));
                else if (op == 13) out.push_back(F("t3 = %s * %s; %s = t3; %s", d, s_, d, nz));
                else if (op == 14) out.push_back(F("t3 = %s & ~%s; %s = t3; %s", d, s_, d, nz));
                else out.push_back(F("t3 = ~%s; %s = t3; %s", s_, d, nz));
            } else {
                int op = (h >> 8) & 3, h1 = (h >> 7) & 1, h2 = (h >> 6) & 1;
                int rs = ((h >> 3) & 7) | (h2 << 3), rd = (h & 7) | (h1 << 3);
                std::string sv = rs == 15 ? hx(a + 4) : R(rs), dv = rd == 15 ? hx(a + 4) : R(rd);
                if (op == 0) {
                    if (rd == 15) {
                        pc_write(dv + " + " + sv, out);
                        flow.fall = false;
                    } else {
                        out.push_back(F("c->r[%d] = %s + %s;", rd, dv.c_str(), sv.c_str()));
                    }
                } else if (op == 1) {
                    out.push_back("rt_subs(c, " + dv + ", " + sv + ");");
                } else if (op == 2) {
                    if (rd == 15) {
                        pc_write(sv, out);
                        flow.fall = false;
                    } else {
                        out.push_back(F("c->r[%d] = %s;", rd, sv.c_str()));
                        if (rd == 14 && rs == 15) flow.lrtargets.push_back(a + 4);
                    }
                } else {
                    if (h1) {
                        out.push_back("t0 = " + sv + "; c->r[14] = " + hx(a + 3) + ";");
                        out.push_back("np = rt_call(c, t0 & ~1u); if (np != " + hx(a + 2) + ") goto dyn;");
                        flow.lrtargets.push_back(a + 2);
                    } else {
                        pc_write(sv, out);
                        flow.fall = false;
                    }
                }
            }
        } else if (top == 9) {
            int rd = (h >> 8) & 7;
            A addr = ((a + 4) & ~3ll) + (h & 0xFF) * 4;
            unsigned v;
            if (img->u32(addr, &v)) out.push_back(F("c->r[%d] = %s; /* =%s */", rd, hx(v).c_str(), X8(addr).c_str()));
            else out.push_back(F("c->r[%d] = %s_rd32(c, %s);", rd, mm, hx(addr).c_str()));
        } else if (top == 10 || top == 11) {
            int op = (h >> 9) & 7, ro = (h >> 6) & 7, rb = (h >> 3) & 7, rd = h & 7;
            std::string eas = F("c->r[%d] + c->r[%d]", rb, ro);
            const char *ea = eas.c_str();
            if (op == 0) out.push_back(F("%s_wr32(c, %s, c->r[%d]);", mm, ea, rd));
            else if (op == 1) out.push_back(F("%s_wr16(c, %s, (u16)c->r[%d]);", mm, ea, rd));
            else if (op == 2) out.push_back(F("%s_wr8(c, %s, (u8)c->r[%d]);", mm, ea, rd));
            else if (op == 3) out.push_back(F("c->r[%d] = %s_rd8s(c, %s);", rd, mm, ea));
            else if (op == 4) out.push_back(F("c->r[%d] = %s_rd32r(c, %s);", rd, mm, ea));
            else if (op == 5) out.push_back(F("c->r[%d] = %s_rd16u(c, %s);", rd, mm, ea));
            else if (op == 6) out.push_back(F("c->r[%d] = %s_rd8(c, %s);", rd, mm, ea));
            else out.push_back(F("c->r[%d] = %s_rd16s(c, %s);", rd, mm, ea));
        } else if (top >= 12 && top <= 15) {
            int b = (h >> 12) & 1, l = (h >> 11) & 1, off = (h >> 6) & 0x1F, rb = (h >> 3) & 7, rd = h & 7;
            off = b ? off : off * 4;
            std::string ea = F("c->r[%d] + %du", rb, off);
            if (l) out.push_back(F("c->r[%d] = %s_rd%s(c, %s);", rd, mm, b ? "8" : "32r", ea.c_str()));
            else out.push_back(F("%s_wr%s(c, %s, c->r[%d]);", mm, b ? "8" : "32", ea.c_str(), rd));
        } else if (top == 16 || top == 17) {
            int l = (h >> 11) & 1, off = ((h >> 6) & 0x1F) * 2, rb = (h >> 3) & 7, rd = h & 7;
            std::string ea = F("c->r[%d] + %du", rb, off);
            if (l) out.push_back(F("c->r[%d] = %s_rd16u(c, %s);", rd, mm, ea.c_str()));
            else out.push_back(F("%s_wr16(c, %s, (u16)c->r[%d]);", mm, ea.c_str(), rd));
        } else if (top == 18 || top == 19) {
            int l = (h >> 11) & 1, rd = (h >> 8) & 7;
            std::string ea = F("c->r[13] + %du", (h & 0xFF) * 4);
            if (l) out.push_back(F("c->r[%d] = %s_rd32(c, %s);", rd, mm, ea.c_str()));
            else out.push_back(F("%s_wr32(c, %s, c->r[%d]);", mm, ea.c_str(), rd));
        } else if (top == 20 || top == 21) {
            int sp = (h >> 11) & 1, rd = (h >> 8) & 7, imm = (h & 0xFF) * 4;
            if (sp) {
                out.push_back(F("c->r[%d] = c->r[13] + %du;", rd, imm));
            } else {
                A v = ((a + 4) & ~3ll) + imm;
                out.push_back(F("c->r[%d] = %s;", rd, hx(v).c_str()));
                if (rd == 14) flow.lrtargets.push_back(v);
            }
        } else if (top == 22 || top == 23) {
            if ((h & 0xFF00) == 0xB000) {
                out.push_back(F("c->r[13] %s= %du;", h & 0x80 ? "-" : "+", (h & 0x7F) * 4));
            } else if ((h & 0xF600) == 0xB400) {
                int l = (h >> 11) & 1, rr_ = (h >> 8) & 1, rl = h & 0xFF;
                std::vector<int> regs;
                for (int i = 0; i < 8; i++)
                    if (rl >> i & 1) regs.push_back(i);
                int n = (int)regs.size() + rr_;
                if (l && n >= 2) {
                    std::vector<int> all = regs;
                    if (rr_) all.push_back(15);
                    out.push_back("t1 = c->r[13];");
                    span_load(out, "t1", all);
                    out.push_back(F("c->r[13] = t1 + %d;", 4 * n));
                    if (rr_) {
                        pc_write("t3", out);
                        flow.fall = false;
                    }
                } else if (l) {
                    int k = 0;
                    out.push_back("t1 = c->r[13];");
                    for (size_t i = 0; i < regs.size(); i++, k++) out.push_back(F("c->r[%d] = %s_rd32(c, t1 + %d);", regs[i], mm, 4 * k));
                    if (rr_) {
                        out.push_back(F("t3 = %s_rd32(c, t1 + %d);", mm, 4 * k));
                        k++;
                    }
                    out.push_back(F("c->r[13] = t1 + %d;", 4 * k));
                    if (rr_) {
                        pc_write("t3", out);
                        flow.fall = false;
                    }
                } else if (n >= 2) {
                    std::vector<int> all = regs;
                    if (rr_) all.push_back(14);
                    out.push_back(F("t1 = c->r[13] - %d;", 4 * n));
                    span_store(out, "t1", all, "");
                    out.push_back("c->r[13] = t1;");
                } else {
                    int k = 0;
                    out.push_back(F("t1 = c->r[13] - %d;", 4 * n));
                    for (size_t i = 0; i < regs.size(); i++, k++) out.push_back(F("%s_wr32(c, t1 + %d, c->r[%d]);", mm, 4 * k, regs[i]));
                    if (rr_) out.push_back(F("%s_wr32(c, t1 + %d, c->r[14]);", mm, 4 * k));
                    out.push_back("c->r[13] = t1;");
                }
            } else if ((h & 0xFF00) == 0xBE00) {
                out.push_back("/* bkpt */");
            } else {
                out.push_back("rt_undefined(c, " + hx(a) + ");");
                problems.push_back(X8(a) + F(": undefined thumb %04X", h));
            }
        } else if (top == 24 || top == 25) {
            int l = (h >> 11) & 1, rb = (h >> 8) & 7, rl = h & 0xFF;
            std::vector<int> regs;
            for (int i = 0; i < 8; i++)
                if (rl >> i & 1) regs.push_back(i);
            int n = (int)regs.size();
            out.push_back(F("t1 = c->r[%d];", rb));
            if (n >= 2) {
                if (l) {
                    out.push_back(F("c->r[%d] = t1 + %d;", rb, 4 * n));
                    span_load(out, "t1", regs);
                } else {
                    span_store(out, "t1", regs, "");
                    out.push_back(F("c->r[%d] = t1 + %d;", rb, 4 * n));
                }
            } else if (l) {
                out.push_back(F("c->r[%d] = t1 + %d;", rb, 4 * n));
                for (int k = 0; k < n; k++) out.push_back(F("c->r[%d] = %s_rd32(c, t1 + %d);", regs[k], mm, 4 * k));
            } else {
                for (int k = 0; k < n; k++) out.push_back(F("%s_wr32(c, t1 + %d, c->r[%d]);", mm, 4 * k, regs[k]));
                out.push_back(F("c->r[%d] = t1 + %d;", rb, 4 * n));
            }
        } else if (top == 26 || top == 27) {
            int cond = (h >> 8) & 0xF;
            if (cond == 0xF) {
                out.push_back(F("if ((np = rt_swi(c, %du, %s)) != 0) goto dyn;", h & 0xFF, hx(a + 2).c_str()));
                flow.lrtargets.push_back(a + 2);
            } else if (cond == 0xE) {
                out.push_back("rt_undefined(c, " + hx(a) + ");");
            } else {
                A off = (A)((h & 0xFF) ^ 0x80) - 0x80;
                Lines body;
                branch(a, a + 4 + off * 2, body, flow);
                out.push_back(std::string("if (") + COND[cond] + ") {");
                for (size_t i = 0; i < body.size(); i++) out.push_back("    " + body[i]);
                out.push_back("}");
            }
        } else if (top == 28) {
            A off = (A)((h & 0x7FF) ^ 0x400) - 0x400;
            branch(a, a + 4 + off * 2, out, flow);
            flow.fall = false;
        } else if (top == 30) {
            unsigned h2;
            if (!img->u16(a + 2, &h2) || ((h2 >> 11) != 29 && (h2 >> 11) != 31)) {
                A off = (A)((h & 0x7FF) ^ 0x400) - 0x400;
                out.push_back("c->r[14] = " + hx(a + 4 + off * 4096) + ";");
                return;
            }
            A off = (A)((((h & 0x7FF) << 11) | (h2 & 0x7FF)) ^ 0x200000) - 0x200000;
            A t = a + 4 + off * 2;
            if ((h2 >> 11) == 29) t &= ~3ll;
            call(a, t, a + 5, out, flow, (h2 >> 11) == 31);
            flow.lrtargets.clear();
            flow.lrtargets.push_back(a + 4);
            r.size = 4;
        } else {
            out.push_back("rt_undefined(c, " + hx(a) + ");");
            problems.push_back(X8(a) + ": lone BL suffix");
        }
    }

    /* ---------------------------------------------------------------- driver */
    bool v_return(A a) const
    {
        if (thumb) {
            unsigned h;
            return img->u16(a, &h) && (h == 0x4770 || (h & 0xFF00) == 0xBD00);
        }
        unsigned w;
        if (!img->u32(a, &w)) return false;
        w &= 0x0FFFFFFF;
        return w == 0x012FFF1E || w == 0x01A0F00E || w == 0x049DF004 ||
               ((w & 0x0E100000) == 0x08100000 && ((w >> 16) & 15) == 13 && (w & 0x8000));
    }

    int v_leave(A a, const std::string &text, bool isCall, const Flow &flow)
    {
        Key me = key(cpu, start);
        std::vector<Callee> ms;
        if (any_of(text, FLAG_UNKNOWN, 4)) {
            if (has(text, "outside known code") && G->V_RET.count(me) && !G->V_ALL) G->V_ALL = true;
            return F_V;
        }
        if (any_of(text, RESUMES, 3)) return 0;
        if (isCall) {
            if (has(text, "rt_call(c, t")) return G->V_IND_IN ? F_V : 0;
            if (!flow.hasCall || has(text, "rt_call(")) return F_V;
            return G->V_IN.count(key(cpu, flow.call)) ? F_V : 0;
        }
        re_callee(text, ms);
        if (!ms.empty() && ms[0].direct && !has(text, "rt_call(")) {
            A h = ms[0].addr;
            G->V_TAIL.insert(std::make_pair(cpu, std::make_pair(start, h)));
            return G->V_IN.count(key(cpu, h)) || G->V_RET.count(me) || G->V_ALL ? F_V : 0;
        }
        if (v_return(a)) return G->V_RET.count(me) ? F_V : 0;
        int size = insns[a].size;
        std::map<A, Insn>::const_iterator prev = insns.find(a - size);
        if (prev != insns.end() && in_list(prev->second.flow.lrtargets, a + size)) return G->V_IND_IN ? F_V : 0;
        if (G->V_RET.count(me) && !G->V_ALL) G->V_ALL = true;
        return G->V_IND_IN || G->V_RET.count(me) ? F_V : 0;
    }

    bool v_thru(const std::set<A> &calls)
    {
        std::set<A> seen;
        std::vector<A> work(1, start);
        std::vector<Callee> ms;
        while (!work.empty()) {
            A a = work.back();
            work.pop_back();
            std::map<A, Insn>::const_iterator it = insns.find(a);
            if (seen.count(a) || it == insns.end()) continue;
            seen.insert(a);
            const Insn &in = it->second;
            std::string text = join(in.lines, " ");
            FlagInfo fi = flag_info(in.lines);
            if (calls.count(a) && has(text, "if (np != ")) {
                if (!in.flow.hasCall || has(text, "rt_call(") || G->V_THRU.count(key(cpu, in.flow.call)))
                    work.insert(work.end(), in.flow.lrtargets.begin(), in.flow.lrtargets.end());
                continue;
            }
            if (has(text, "goto dyn") && !has(text, "rt_service(") && !any_of(text, RESUMES, 3)) {
                re_callee(text, ms);
                if (!(!ms.empty() && ms[0].direct) || G->V_THRU.count(key(cpu, ms[0].addr)) || v_return(a)) return true;
            }
            if (fi.kills & F_V) continue;
            work.insert(work.end(), in.flow.targets.begin(), in.flow.targets.end());
            work.insert(work.end(), in.flow.lrtargets.begin(), in.flow.lrtargets.end());
            if (in.flow.fall) work.push_back(a + in.size);
        }
        return false;
    }

    void v_facts(const std::set<A> &calls, const std::unordered_map<A, int> &live_in)
    {
        Key me = key(cpu, start);
        std::unordered_map<A, int>::const_iterator li = live_in.find(start);
        if (li != live_in.end() && (li->second & F_V)) G->V_IN.insert(me);
        if (!G->V_THRU.count(me) && v_thru(calls)) G->V_THRU.insert(me);
        for (std::set<A>::const_iterator c = calls.begin(); c != calls.end(); ++c) {
            const Insn &in = insns[*c];
            bool read = false;
            for (size_t i = 0; i < in.flow.lrtargets.size(); i++) {
                li = live_in.find(in.flow.lrtargets[i]);
                if (li != live_in.end() && (li->second & F_V)) read = true;
            }
            if (!read) continue;
            if (in.flow.hasCall && !has(join(in.lines, " "), "rt_call(")) G->V_RET.insert(key(cpu, in.flow.call));
            else if (!G->V_ALL) G->V_ALL = true;
        }
    }

    struct Live {
        std::unordered_map<A, int> in, out;
    };

    void liveness(const std::vector<A> &addrs, const std::map<A, FlagInfo> &info, const std::map<A, A> &fused, bool with_soft,
                  Live &lv)
    {
        std::vector<int> li(addrs.size(), 0), lo(addrs.size(), 0);
        std::unordered_map<A, size_t> at;
        std::vector<const Insn *> ins(addrs.size());
        std::vector<const FlagInfo *> fis(addrs.size());
        std::vector<char> isFused(addrs.size());
        for (size_t i = 0; i < addrs.size(); i++) {
            at[addrs[i]] = i;
            ins[i] = &insns[addrs[i]];
            fis[i] = &info.find(addrs[i])->second;
            isFused[i] = fused.count(addrs[i]) != 0;
        }
        bool changed = true;
        while (changed) {
            changed = false;
            for (size_t i = addrs.size(); i-- > 0;) {
                const Insn &in = *ins[i];
                const FlagInfo &fi = *fis[i];
                std::unordered_map<A, size_t>::const_iterator f;
                int out = 0;
                if (in.flow.fall && (f = at.find(addrs[i] + in.size)) != at.end()) out = li[f->second];
                for (size_t t = 0; t < in.flow.targets.size(); t++)
                    if ((f = at.find(in.flow.targets[t])) != at.end()) out |= li[f->second];
                int p = out & F_ALL, g = out >> 4;
                if (fi.cond == 1) {
                    g &= ~fi.ikills;
                } else {
                    p &= ~fi.kills;
                    g &= ~fi.kills;
                    if (fi.writes & F_Z) p |= g, g = 0;
                }
                int v = fi.reads | (with_soft ? fi.soft : 0) | p | g << 4;
                if (fi.cond >= 0 && !isFused[i]) {
                    int gd = cond_guard(fi.cond);
                    v |= (COND_READS[fi.cond] & ~gd) | gd << 4;
                }
                lo[i] = out;
                if (v != li[i]) li[i] = v, changed = true;
            }
        }
        lv.in.clear();
        lv.out.clear();
        for (size_t i = 0; i < addrs.size(); i++) {
            lv.in[addrs[i]] = (li[i] | li[i] >> 4) & F_ALL;
            lv.out[addrs[i]] = (lo[i] | lo[i] >> 4) & F_ALL;
        }
    }

    static int get(const std::unordered_map<A, int> &d, A a)
    {
        std::unordered_map<A, int>::const_iterator it = d.find(a);
        return it == d.end() ? 0 : it->second;
    }

    bool fuse_flags(bool rewrite = true)
    {
        std::vector<A> addrs;
        std::map<A, FlagInfo> info;
        std::set<A> calls;
        std::vector<Callee> ms;
        std::vector<FlagUse> uses;
        bool returns = G->FLAG_RET.count(key(cpu, start)) != 0;
        for (std::map<A, Insn>::iterator it = insns.begin(); it != insns.end(); ++it) addrs.push_back(it->first);
        for (size_t n = 0; n < addrs.size(); n++) {
            A a = addrs[n];
            const Insn &in = insns[a];
            FlagInfo fi = flag_info(in.lines);
            std::string text = join(in.lines, " ");
            bool isCall = !in.flow.lrtargets.empty() && !any_of(text, RESUMES, 3);
            if (has(text, "goto dyn")) {
                re_callee(text, ms);
                for (size_t i = 0; i < ms.size(); i++) {
                    std::map<Key, int>::const_iterator fe = G->FLAG_ENTRY.find(key(cpu, ms[i].addr));
                    if (fe != G->FLAG_ENTRY.end()) fi.reads |= fe->second;
                }
                if (isCall || !has(text, "rt_service(")) fi.reads |= v_leave(a, text, isCall, in.flow);
                if (returns && !isCall) {
                    fi.reads |= F_ALL;
                    if (in.flow.targets.empty()) {
                        for (size_t i = 0; i < ms.size(); i++) {
                            if (!G->FLAG_RET.count(key(cpu, ms[i].addr))) {
                                Violation v = {false, cpu, true, ms[i].addr, a, F_ALL};
                                G->FLAG_VIOLATIONS.push_back(v);
                            }
                        }
                    }
                }
            }
            if (isCall) calls.insert(a);
            if (isCall && has(text, "if (np != ")) {
                fi.writes = F_ALL;
                fi.ikills = (in.flow.hasCall && !has(text, "rt_call(") && !G->V_THRU.count(key(cpu, in.flow.call))) ? F_ALL
                                                                                                                   : F_ALL & ~F_V;
                if (fi.cond < 0) fi.kills = fi.ikills;
            }
            info[a] = fi;
        }
        std::map<A, A> fused;                           /* a conditional instruction -> its compare */
        std::vector<std::pair<A, std::pair<int, SubsMatch> > > setters;
        std::vector<std::pair<A, std::pair<int, NzMatch> > > nzset;
        for (size_t n = 0; n < addrs.size(); n++) {
            A a = addrs[n];
            const FlagInfo &fi = info[a];
            const Insn &in = insns[a];
            const Lines &lines = in.lines;
            if (fi.cond >= 0 || calls.count(a)) continue;
            std::vector<int> wl;
            for (size_t i = 0; i < lines.size(); i++) {
                bool w = any_of(lines[i], FLAG_SETTERS, 4);
                if (!w) {
                    re_flag(lines[i], uses);
                    for (size_t u = 0; u < uses.size(); u++)
                        if (uses[u].assigned) w = true;
                }
                if (w) wl.push_back((int)i);
            }
            bool nzOnly = false;
            if (fi.kills == F_ALL) {
                SubsMatch sm;
                int count = 0;
                if (wl.size() != 1 || re_subs(lines[wl[0]], &sm) != 1) continue;
                for (int s = 0; s < 4; s++) {
                    size_t p = 0;
                    while ((p = lines[wl[0]].find(FLAG_SETTERS[s], p)) != std::string::npos) count++, p += strlen(FLAG_SETTERS[s]);
                }
                if (count != 1) continue;
                setters.push_back(std::make_pair(a, std::make_pair(wl[0], sm)));
            } else {
                std::vector<int> nl, nz;
                NzMatch nm;
                for (size_t k = 0; k < wl.size(); k++) {
                    const std::string &ln = lines[wl[k]];
                    if (re_nz(ln, NULL) > 0) nl.push_back(wl[k]);
                    bool w = any_of(ln, FLAG_SETTERS, 4);
                    if (!w) {
                        re_flag(ln, uses);
                        for (size_t u = 0; u < uses.size(); u++)
                            if (uses[u].assigned && (uses[u].bit == F_N || uses[u].bit == F_Z)) w = true;
                    }
                    if (w) nz.push_back(wl[k]);
                }
                if (nl.size() != 1 || nz != nl || has(lines[nl[0]], "if (") || re_nz(lines[nl[0]], &nm) != 1) continue;
                nzset.push_back(std::make_pair(a, std::make_pair(nl[0], nm)));
                nzOnly = true;
            }
            if (!in.flow.fall || !in.flow.targets.empty() || in.flow.hasCall || !in.flow.lrtargets.empty()) continue;
            A x = a + in.size;
            std::map<A, Insn>::const_iterator xi;
            while ((xi = insns.find(x)) != insns.end() && !labels.count(x)) {
                const FlagInfo &f2 = info[x];
                if (f2.cond >= 0 && (!nzOnly || f2.cond == 0 || f2.cond == 1 || f2.cond == 4 || f2.cond == 5)) fused[x] = a;
                if (f2.writes || !xi->second.flow.fall) break;
                x += xi->second.size;
            }
        }
        Live lv;
        liveness(addrs, info, fused, false, lv);
        {
            std::map<Key, int>::const_iterator fe = G->FLAG_ENTRY.find(key(cpu, start));
            int entry = fe == G->FLAG_ENTRY.end() ? 0 : fe->second;
            if (get(lv.in, start) & ~entry & ~F_KEPT) {
                Violation v = {true, cpu, true, start, 0, get(lv.in, start) & ~F_KEPT};
                G->FLAG_VIOLATIONS.push_back(v);
            }
        }
        for (std::set<A>::const_iterator c = calls.begin(); c != calls.end(); ++c) {
            const Insn &in = insns[*c];
            if (in.flow.hasCall && G->FLAG_RET.count(key(cpu, in.flow.call))) continue;
            for (size_t i = 0; i < in.flow.lrtargets.size(); i++) {
                A t = in.flow.lrtargets[i];
                if (get(lv.in, t) & ~F_KEPT) {
                    Violation v = {false, cpu, in.flow.hasCall, in.flow.call, t, get(lv.in, t) & ~F_KEPT};
                    G->FLAG_VIOLATIONS.push_back(v);
                }
            }
        }
        if (!rewrite) {
            liveness(addrs, info, fused, true, lv);
            v_facts(calls, lv.in);
            return false;
        }
        liveness(addrs, info, fused, true, lv);
        std::set<A> users;
        for (std::map<A, A>::const_iterator f = fused.begin(); f != fused.end(); ++f) users.insert(f->second);
        for (size_t n = 0; n < setters.size(); n++) {
            A a = setters[n].first;
            const SubsMatch &mt = setters[n].second.second;
            std::string &ln = insns[a].lines[setters[n].second.first];
            std::string neu;
            const char *x = mt.a.c_str(), *y = mt.b.c_str();
            int lo = get(lv.out, a);
            G->FLAG_STATS[0] += 1;
            if (users.count(a))
                neu = lo & ~F_V ? F("rt_subsf(c, %s, %s, &fa, &fb)", x, y)
                      : lo ? F("rt_subvf(c, %s, %s, &fa, &fb)", x, y) : F("rt_subf(%s, %s, &fa, &fb)", x, y);
            else if (!(lo & ~F_V)) neu = lo ? F("rt_subvs(c, %s, %s)", x, y) : F("(%s - %s)", x, y);
            else continue;
            G->FLAG_STATS[1] += lo & ~F_V ? 0 : 1;
            G->FLAG_STATS[3] += lo == F_V ? 1 : 0;
            ln = ln.substr(0, mt.start) + neu + ln.substr(mt.end);
        }
        for (size_t n = 0; n < nzset.size(); n++) {
            A a = nzset[n].first;
            const NzMatch &mt = nzset[n].second.second;
            std::string &ln = insns[a].lines[nzset[n].second.first];
            int keep = get(lv.out, a) & (F_N | F_Z);
            bool user = users.count(a) != 0;
            G->FLAG_STATS[4] += 1;
            if (!user && keep) continue;
            std::string neu = (keep ? ln.substr(mt.start, mt.end - mt.start) + " " : std::string()) +
                              (user ? "fa = " + mt.name + "; fb = 0;" : std::string());
            G->FLAG_STATS[5] += keep ? 0 : 1;
            ln = ln.substr(0, mt.start) + neu + ln.substr(mt.end);
        }
        for (std::map<A, A>::const_iterator f = fused.begin(); f != fused.end(); ++f) {
            insns[f->first].lines[0] = std::string("if (") + COND_SUB[info[f->first].cond] + ") {";
            G->FLAG_STATS[2] += 1;
        }
        return !fused.empty();
    }

    bool decode(A a, Insn &r)
    {
        unsigned w;
        if (thumb) {
            if (!img->u16(a, &w)) return false;
            thumb_insn(a, w, r);
        } else {
            if (!img->u32(a, &w)) return false;
            arm(a, w, r);
        }
        return true;
    }

    void run()
    {
        std::vector<A> work(1, start);
        for (size_t i = 0; i < extra.size(); i++) work.push_back(extra[i].first);
        while (!work.empty()) {
            A a = work.back();
            work.pop_back();
            if (insns.count(a)) continue;
            if (hasEnd && !(start <= a && a < end) && !in_extra(a)) {
                problems.push_back(X8(a) + ": flow leaves function");
                continue;
            }
            Insn r;
            if (!decode(a, r)) {
                problems.push_back(X8(a) + ": outside image");
                continue;
            }
            for (size_t i = 0; i < r.flow.targets.size(); i++) {
                labels.insert(r.flow.targets[i]);
                work.push_back(r.flow.targets[i]);
            }
            for (size_t i = 0; i < r.flow.lrtargets.size(); i++) {
                A t = r.flow.lrtargets[i];
                if (local(t) && img->has32(t & ~3ll) && (!hasEnd || (start <= t && t < end) || in_extra(t))) {
                    labels.insert(t);
                    work.push_back(t);
                }
            }
            if (r.flow.fall) {
                A nxt = a + r.size;
                if (nxt != start && is_entry(nxt)) {
                    r.lines.push_back("np = " + invoke(nxt) + "; goto dyn; /* falls through */");
                    r.flow.fall = false;
                } else {
                    work.push_back(nxt);
                }
            }
            insns[a] = r;
        }
    }

    /* gx_ports: the known constants of registers 0-15 and, from 16, frame slots */
    typedef std::map<int, unsigned> St;

    static void kill(St &st, int r)
    {
        st.erase(r);
        if (r == 13) st.erase(st.lower_bound(16), st.end());
    }
    static void kill_call(St &st)
    {
        static const int rs[6] = {0, 1, 2, 3, 12, 14};
        for (int i = 0; i < 6; i++) kill(st, rs[i]);
    }

    St gx_step(A a, St st)
    {
        unsigned w = 0, nw;
        img->u32(a, &w);
        bool always = (w >> 28) == 14;
        int rn = (w >> 16) & 15, rd = (w >> 12) & 15;
        if (!always && (w >> 28) != 15) {
            if ((w & 0x0E108000) == 0x08108000) return st;
            if ((w & 0x0FEFF000) == 0x028DD000 && img->u32(a + 4, &nw) && (nw >> 28) == (w >> 28) &&
                (nw & 0x0E108000) == 0x08108000)
                return st;
        }
        if ((w >> 28) == 15) {
            kill_call(st);
        } else if ((w & 0x0C000000) == 0x04000000 && !((w >> 25 & 1) && (w >> 4 & 1))) {
            bool load = w >> 20 & 1, pre = w >> 24 & 1, wb = w >> 21 & 1, imm = !(w >> 25 & 1);
            bool hasSlot = imm && rn == 13 && pre && !wb && (w >> 23 & 1);
            int slot = 16 + (w & 0xFFC);
            if (load) {
                if (rd == 15) return St();
                kill(st, rd);
                if (imm && rn == 15 && pre && !wb && always && !(w >> 22 & 1)) {
                    unsigned v;
                    A off = w & 0xFFF;
                    if (img->u32(a + 8 + (w >> 23 & 1 ? off : -off), &v)) st[rd] = v;
                } else if (hasSlot && st.count(slot) && always && !(w >> 22 & 1) && !(w & 3)) {
                    st[rd] = st[slot];
                }
            } else if (hasSlot) {
                st.erase(slot);
                if (st.count(rd) && always && !(w >> 22 & 1) && !(w & 3)) st[slot] = st[rd];
            } else if (rn == 13) {
                kill(st, 13);
            }
            if (!pre || wb) kill(st, rn);
        } else if ((w & 0x0E000000) == 0x02000000 && (w & 0x0FB00000) != 0x03200000) {
            int op = w >> 21 & 15;
            unsigned imm = ror32(w & 0xFF, ((w >> 8) & 0xF) * 2);
            if (op >= 8 && op <= 11) {
            } else if (rd == 15) {
                return St();
            } else if (always && op == 13) {
                st[rd] = imm;
            } else if (always && (op == 2 || op == 4) && st.count(rn)) {
                st[rd] = op == 4 ? st[rn] + imm : st[rn] - imm;
            } else {
                kill(st, rd);
            }
        } else if ((w & 0x0E000000) == 0x02000000) {
        } else if ((w & 0x0E000090) == 0x00000090) {
            if ((w & 0x60) == 0) {
                kill(st, rn);
                kill(st, rd);
            } else if ((w >> 20 & 1) || (w & 0x60) != 0x20) {
                if (rd == 15) return St();
                if (w >> 20 & 1) {
                    kill(st, rd);
                } else if ((w & 0x60) == 0x40) {
                    kill(st, rd);
                    kill(st, rd + 1);
                }
                if (!(w >> 24 & 1) || (w >> 21 & 1) || (rn == 13 && !(w >> 20 & 1))) kill(st, rn);
            } else if (!(w >> 24 & 1) || (w >> 21 & 1) || rn == 13) {
                kill(st, rn);
            }
        } else if ((w & 0x0E000000) == 0x00000000) {
            int op = w >> 21 & 15;
            if ((w >> 23 & 3) == 2 && !(w >> 20 & 1)) {
                if ((w & 0x0FFFFFF0) == 0x012FFF30) {
                    kill_call(st);
                } else if ((w & 0x0FFFFFF0) != 0x012FFF10 && (w & 0x0FB0FFF0) != 0x0120F000) {
                    if (rd == 15) return St();
                    kill(st, rd);
                }
            } else if (op >= 8 && op <= 11) {
            } else if (rd == 15) {
                return St();
            } else if (always && op == 13 && !(w & 0xFF0) && st.count(w & 15)) {
                unsigned v = st[w & 15];
                kill(st, rd);
                st[rd] = v;
            } else {
                kill(st, rd);
            }
        } else if ((w & 0x0E000000) == 0x08000000) {
            if (w >> 20 & 1) {
                if (w & 0x8000) return St();
                for (int r = 0; r < 15; r++)
                    if (w >> r & 1) kill(st, r);
            }
            if ((w >> 21 & 1) || rn == 13) kill(st, rn);
        } else if ((w & 0x0F000000) == 0x0A000000) {
        } else if ((w & 0x0F000000) == 0x0B000000) {
            kill_call(st);
        } else {
            return St();
        }
        return st;
    }

    int gx_ports()
    {
        if (cpu != 9 || thumb) return 0;
        std::map<A, St> state;
        std::vector<A> work(1, start);
        state[start] = St();
        while (!work.empty()) {
            A a = work.back();
            work.pop_back();
            std::map<A, Insn>::const_iterator it = insns.find(a);
            if (it == insns.end()) continue;
            const Insn &in = it->second;
            St out = gx_step(a, state[a]);
            std::vector<A> nxt = in.flow.targets;
            nxt.insert(nxt.end(), in.flow.lrtargets.begin(), in.flow.lrtargets.end());
            if (in.flow.fall) nxt.push_back(a + in.size);
            for (size_t i = 0; i < nxt.size(); i++) {
                A t = nxt[i];
                if (!insns.count(t)) continue;
                std::map<A, St>::iterator s = state.find(t);
                if (s == state.end()) {
                    state[t] = out;
                    work.push_back(t);
                } else {
                    St mrg;
                    for (St::const_iterator r = s->second.begin(); r != s->second.end(); ++r) {
                        St::const_iterator o = out.find(r->first);
                        if (o != out.end() && o->second == r->second) mrg.insert(*r);
                    }
                    if (mrg != s->second) {
                        s->second = mrg;
                        work.push_back(t);
                    }
                }
            }
        }
        int n = 0;
        for (std::map<A, Insn>::iterator it = insns.begin(); it != insns.end(); ++it) {
            A a = it->first;
            unsigned w = 0;
            img->u32(a, &w);
            int rn = (w >> 16) & 15, rd = (w >> 12) & 15, count = 0;
            std::map<A, St>::const_iterator s = state.find(a);
            if (s == state.end() || (w & 0x0F700000) != 0x05000000 || !s->second.count(rn) || rd == 15) continue;
            A off = w & 0xFFF;
            A addr = ((A)s->second.find(rn)->second + (w >> 23 & 1 ? off : -off)) & 0xFFFFFFFFll;
            std::string old = F("m9_wr32(c, t0, c->r[%d]);", rd);
            Lines &lines = it->second.lines;
            for (size_t i = 0; i < lines.size(); i++) count += has(lines[i], old.c_str());
            if (addr >= 0x04000400 && addr < 0x04000600 && !(addr & 3) && count == 1) {
                std::string neu = addr < 0x04000440 ? F("RT_GX_FIFO(c, t0, c->r[%d]);", rd)
                                                    : F("RT_GX_PORT(c, t0, 0x%02X, c->r[%d]);", (int)((addr - 0x04000400) >> 2), rd);
                for (size_t i = 0; i < lines.size(); i++) lines[i] = replace_all(lines[i], old, neu);
                n++;
            }
        }
        return n;
    }

    Lines emit(const std::string &name)
    {
        run();
        gx_ports();
        Lines lines;
        lines.push_back("u32 " + name + "(Cpu *c)");
        lines.push_back("{");
        lines.push_back("    const u32 ret = c->r[14] & ~1u;");
        lines.push_back("    u32 t0, t1, t2, t3, sc, np; u64 t64; rt_w32 *mp;");
        lines.push_back("    (void)t0; (void)t1; (void)t2; (void)t3; (void)sc; (void)t64;");
        lines.push_back("");
        lines.push_back("    if (c->budget <= 0 && (np = rt_service(c, " + hx(start) + ")) != 0) goto dyn;");
        bool arm9 = cpu == 9 && !thumb;
        const Native *native = arm9 ? native_for(*img, start) : NULL;
        if (native != NULL)
            lines.push_back(F(native->np ? "    if ((np = %s(c)) != 0) goto dyn; /* armgen.py NATIVE */"
                                         : "    if (%s(c)) return ret; /* armgen.py NATIVE */",
                              native->fn));
        bool hEntry = G->HOST_HOOKS.count(key(cpu, start)) != 0;
        if (hEntry) {
            lines.push_back("H_ENTRY:");
            lines.push_back("    if ((np = rt_tv_hook(c, " + hx(start) + ")) != 0) goto dyn; /* game_data/hooks.txt */");
        }
        std::set<A> patches;
        for (std::map<Key, std::vector<A> >::const_iterator p = G->PATCHES.begin(); p != G->PATCHES.end(); ++p) {
            A site = (A)(p->first & 0xFFFFFFFFFFll);
            if ((int)(p->first >> 40) != cpu || site == start || !insns.count(site)) continue;
            patches.insert(site);
            labels.insert(site);
            for (size_t k = 0; k < p->second.size(); k++)
                if (insns.count(p->second[k])) labels.insert(p->second[k]);
        }
        if (fuse_flags()) lines.insert(lines.begin() + 4, "    u32 fa = 0, fb = 0; /* the last compare's operands (fuse_flags) */");
        std::vector<A> addrs;
        for (std::map<A, Insn>::iterator it = insns.begin(); it != insns.end(); ++it) addrs.push_back(it->first);
        if (!addrs.empty() && addrs[0] != start) lines.push_back("    goto L_" + X8(start) + ";");
        std::set<A> block_starts = labels;
        for (size_t i = 0; i < addrs.size(); i++) {
            const Insn &in = insns[addrs[i]];
            if (!in.flow.fall || !in.flow.targets.empty() || in.flow.hasCall || !in.flow.lrtargets.empty())
                block_starts.insert(addrs[i] + in.size);
        }
        bool hasPrev = false;
        A prev_end = 0;
        for (size_t idx = 0; idx < addrs.size(); idx++) {
            A a = addrs[idx];
            const Insn &in = insns[a];
            if (hasPrev && prev_end != a) {
                lines.push_back("    goto L_" + X8(prev_end) + ";");
                labels.insert(prev_end);
            }
            if (labels.count(a)) lines.push_back("L_" + X8(a) + ":");
            if (patches.count(a))
                lines.push_back("    if ((np = rt_tv_patch(c, " + hx(a) + ")) != 0) goto dyn; /* game_data/hooks.txt */");
            if (block_starts.count(a) || idx == 0) {
                int n = 0;
                size_t k = idx;
                while (k < addrs.size()) {
                    n++;
                    int sz = insns[addrs[k]].size;
                    k++;
                    if (k < addrs.size() && (block_starts.count(addrs[k]) || addrs[k] != addrs[k - 1] + sz)) break;
                }
                lines.push_back(F("    c->budget -= %d;", n));
            }
            lines.push_back("    /* " + X8(a) + " */");
            for (size_t i = 0; i < in.lines.size(); i++)
                if (!in.lines[i].empty()) lines.push_back("    " + in.lines[i]);
            hasPrev = in.flow.fall;
            prev_end = a + in.size;
        }
        if (hasPrev) {
            lines.push_back("    goto L_" + X8(prev_end) + ";");
            if (!insns.count(prev_end)) problems.push_back(X8(prev_end) + ": falls off decoded code");
        }
        for (std::set<A>::const_iterator x = labels.begin(); x != labels.end(); ++x) {
            if (insns.count(*x)) continue;
            lines.push_back("L_" + X8(*x) + ":");
            lines.push_back("    rt_missing_code(c, " + hx(*x) + "); np = " + hx(*x) + "; goto dyn;");
        }
        lines.push_back("dyn:");
        lines.push_back("    if (np == ret) return np;");
        bool any = false;
        for (std::set<A>::const_iterator x = labels.begin(); x != labels.end(); ++x) {
            if (!insns.count(*x)) continue;
            if (!any) lines.push_back("    switch (np) {"), any = true;
            lines.push_back("    case " + hx(*x) + ": goto " + (hEntry && *x == start ? std::string("H_ENTRY") : "L_" + X8(*x)) + ";");
        }
        if (any) lines.push_back("    }");
        lines.push_back("    if ((t0 = rt_call_entry(c, np)) != 1u) { np = t0; goto dyn; }");
        lines.push_back("    return rt_unwind(c, np, " + hx(start) + ");");
        lines.push_back("}");
        /* call_sites */
        int sites = 0;
        for (size_t i = 0; i < lines.size(); i++) {
            if (has(lines[i], "rt_call(c, t0 & ~1u)")) {
                lines[i] = replace_all(lines[i], "rt_call(c, t0 & ~1u)", F("rt_call_site(c, t0 & ~1u, &S_%s[%d])", name.c_str(), sites));
                sites++;
            }
        }
        if (sites) lines.insert(lines.begin(), F("static RtSite S_%s[%d];", name.c_str(), sites));
        /* In address order. The script lists these in set order, which is arbitrary. */
        for (std::set<A>::const_iterator x = labels.begin(); x != labels.end(); ++x)
            if (!insns.count(*x)) problems.push_back(X8(*x) + ": label without code");
        return lines;
    }
};
