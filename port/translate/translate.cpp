/* C++ version of tools/recomp/recomp.py (--rom, --bundle) and tools/blz.py (translate.h). The
 * output must be identical to the scripts'. Left out: coverage lists (--only), options from the
 * environment, and the inputs of a checkout. */
#include "translate.h"

#include <algorithm>
#include <ctype.h>
#include <map>
#include <set>
#include <stdarg.h>
#include <stdexcept>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#define MAKE_DIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define MAKE_DIR(p) mkdir(p, 0755)
#endif

namespace {

#include "armgen.inc"

typedef std::vector<unsigned char> Bytes;

struct Stop : std::runtime_error {
    explicit Stop(const std::string &why) : std::runtime_error(why) {}
};
struct Cancelled {};

/* ---- SHA-1 (FIPS 180-1) ---- */

struct Sha1 {
    unsigned h[5];
    unsigned long long len;
    unsigned char buf[64];
    int used;

    Sha1() : len(0), used(0)
    {
        h[0] = 0x67452301u, h[1] = 0xEFCDAB89u, h[2] = 0x98BADCFEu, h[3] = 0x10325476u, h[4] = 0xC3D2E1F0u;
    }
    static unsigned rol(unsigned v, int s) { return (v << s) | (v >> (32 - s)); }
    void block(const unsigned char *p)
    {
        unsigned w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        int i;
        for (i = 0; i < 16; i++) w[i] = ((unsigned)p[i * 4] << 24) | (p[i * 4 + 1] << 16) | (p[i * 4 + 2] << 8) | p[i * 4 + 3];
        for (; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        for (i = 0; i < 80; i++) {
            unsigned f, k, t;
            if (i < 20) f = (b & c) | (~b & d), k = 0x5A827999u;
            else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1u;
            else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDCu;
            else f = b ^ c ^ d, k = 0xCA62C1D6u;
            t = rol(a, 5) + f + e + k + w[i];
            e = d, d = c, c = rol(b, 30), b = a, a = t;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    }
    void update(const void *data, size_t n)
    {
        const unsigned char *p = (const unsigned char *)data;
        len += n;
        while (n > 0) {
            size_t take = 64 - used < n ? 64 - used : n;
            memcpy(buf + used, p, take);
            used += (int)take, p += take, n -= take;
            if (used == 64) block(buf), used = 0;
        }
    }
    std::string hex()
    {
        unsigned long long bits = len * 8;
        unsigned char pad = 0x80, zero = 0, l[8];
        update(&pad, 1);
        while (used != 56) update(&zero, 1);
        for (int i = 0; i < 8; i++) l[i] = (unsigned char)(bits >> (56 - 8 * i));
        update(l, 8);
        return F("%08x%08x%08x%08x%08x", h[0], h[1], h[2], h[3], h[4]);
    }
};

/* ---- Files ---- */

std::string path_join(const std::string &dir, const char *name)
{
    if (dir.empty()) return name;
    char last = dir[dir.size() - 1];
    return last == '/' || last == '\\' ? dir + name : dir + "/" + name;
}

Bytes read_file(const std::string &path)
{
    FILE *f = fopen(path.c_str(), "rb");
    Bytes out;
    unsigned char chunk[65536];
    size_t got;
    if (f == NULL) throw Stop("cannot read " + path);
    while ((got = fread(chunk, 1, sizeof chunk, f)) > 0) out.insert(out.end(), chunk, chunk + got);
    fclose(f);
    return out;
}

bool file_exists(const std::string &path)
{
    FILE *f = fopen(path.c_str(), "rb");
    if (f == NULL) return false;
    fclose(f);
    return true;
}

/* The lines of a text file without their ends, as Python's str.splitlines. */
std::vector<std::string> read_lines(const std::string &path)
{
    Bytes b = read_file(path);
    std::vector<std::string> out;
    std::string line;
    for (size_t i = 0; i < b.size(); i++) {
        if (b[i] == '\n') {
            if (!line.empty() && line[line.size() - 1] == '\r') line.erase(line.size() - 1);
            out.push_back(line);
            line.clear();
        } else {
            line += (char)b[i];
        }
    }
    if (!line.empty()) out.push_back(line);
    return out;
}

/* Python's str.split(): the words between runs of white space. */
std::vector<std::string> split(const std::string &s)
{
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && isspace((unsigned char)s[i])) i++;
        size_t j = i;
        while (j < s.size() && !isspace((unsigned char)s[j])) j++;
        if (j > i) out.push_back(s.substr(i, j - i));
        i = j;
    }
    return out;
}

void make_dirs(const std::string &path)
{
    for (size_t i = 1; i <= path.size(); i++)
        if (i == path.size() || path[i] == '/' || path[i] == '\\') MAKE_DIR(path.substr(0, i).c_str());
}

unsigned rd32(const Bytes &b, size_t off)
{
    if (off + 4 > b.size()) throw Stop("the ROM's code ends before a word it names");
    return b[off] | (b[off + 1] << 8) | (b[off + 2] << 16) | ((unsigned)b[off + 3] << 24);
}

/* ---- tools/blz.py ---- */

Bytes blz_decompress(const Bytes &data)
{
    if (data.size() < 8) throw Stop("the ARM9 program is too short to be compressed");
    unsigned top_bottom = rd32(data, data.size() - 8), inc_len = rd32(data, data.size() - 4);
    size_t enc_len = top_bottom & 0xFFFFFF, hdr_len = top_bottom >> 24;
    if (inc_len == 0) return data;
    if (enc_len > data.size() || hdr_len > data.size()) throw Stop("the ARM9 program's compression footer is not one");
    Bytes out(data);
    out.resize(data.size() + inc_len);
    size_t src = data.size() - hdr_len, dst = out.size(), stop = data.size() - enc_len;
    while (src > stop) {
        unsigned flags = out[--src];
        for (int i = 0; i < 8; i++) {
            if (src <= stop) break;
            if (flags & 0x80) {
                if (src < 2) throw Stop("the ARM9 program's compressed data is damaged");
                src -= 2;
                unsigned b2 = out[src], b1 = out[src + 1];
                unsigned length = (b1 >> 4) + 3, disp = (((b1 & 0x0F) << 8) | b2) + 3;
                for (unsigned k = 0; k < length; k++) {
                    if (dst == 0 || dst - 1 + disp >= out.size()) throw Stop("the ARM9 program's compressed data is damaged");
                    dst--;
                    out[dst] = out[dst + disp];
                }
            } else {
                if (src == 0 || dst == 0) throw Stop("the ARM9 program's compressed data is damaged");
                src--, dst--;
                out[dst] = out[src];
            }
            flags = (flags << 1) & 0xFF;
        }
    }
    if (dst != stop) throw Stop("the ARM9 program's compressed data ends in the wrong place");
    return out;
}

/* ---- One translation ---- */

struct Func {
    A addr;
    bool thumb, hasSize;
    A size;
    std::string name;
    bool operator<(const Func &o) const
    {
        if (addr != o.addr) return addr < o.addr;
        if (thumb != o.thumb) return !thumb;
        A s = hasSize ? size : -1, os = o.hasSize ? o.size : -1;
        if (s != os) return s < os;
        return name < o.name;
    }
};

struct Translation {
    Globals g;
    std::string outDir;
    RhTranslateProgress progress;
    void *user;
    volatile int *cancel;
    /* the progress bar: a stage is a share of the whole */
    double lo, hi;
    std::string text;
    int last;
    /* the code (the images point into these) */
    Bytes arm9, itcm, arm7;
    /* the image's program code: the SHA-1 of its ARM9 and ARM7 as it stores them */
    std::string codeSha;
    /* what was written: name -> contents */
    std::map<std::string, std::string> written;

    Translation() : progress(NULL), user(NULL), cancel(NULL), lo(0), hi(0), last(-1) {}

    void stage(double share, const char *what)
    {
        lo = hi;
        hi = hi + share > 1.0 ? 1.0 : hi + share;
        text = what;
        step(0, 1);
    }
    void step(long long done, long long total)
    {
        int v = (int)(1000 * (lo + (hi - lo) * (total ? (double)done / (double)total : 1.0)));
        if (cancel != NULL && *cancel) throw Cancelled();
        if (progress != NULL && v != last) progress(user, last = v, text.c_str());
    }

    void write(const char *name, const std::string &content)
    {
        std::string path = path_join(outDir, name);
        FILE *f = fopen(path.c_str(), "wb");
        if (f == NULL || fwrite(content.data(), 1, content.size(), f) != content.size()) {
            if (f != NULL) fclose(f);
            throw Stop("cannot write " + path);
        }
        fclose(f);
        written[name] = content;
    }
    void write_lines(const char *name, const std::vector<std::string> &lines) { write(name, join(lines, "\n") + "\n"); }

    /* rom_code: the game's code straight from the cartridge image, as dsd extracts it */
    void rom_code(const std::string &path)
    {
        static const unsigned char mark[4] = {0x21, 0x06, 0xC0, 0xDE};
        FILE *f = fopen(path.c_str(), "rb");
        Bytes head(0x4000), raw;
        if (f == NULL) throw Stop("the ROM cannot be read: " + path);
        if (fread(&head[0], 1, head.size(), f) != head.size() || memcmp(&head[0x0C], "BRJE", 4) != 0) {
            fclose(f);
            throw Stop(path + " is not Radiant Historia (USA): its game code is not BRJE");
        }
        unsigned a9_off = rd32(head, 0x20), a9_base = rd32(head, 0x28), a9_size = rd32(head, 0x2C);
        unsigned a7_off = rd32(head, 0x30), a7_size = rd32(head, 0x3C);
        if (a9_size == 0 || a9_size > (16u << 20) || a7_size == 0 || a7_size > (16u << 20)) {
            fclose(f);
            throw Stop(path + ": its header's program sizes are not a DS ROM's");
        }
        raw.resize(a9_size);
        arm7.resize(a7_size);
        bool ok = fseek(f, (long)a9_off, SEEK_SET) == 0 && fread(&raw[0], 1, a9_size, f) == a9_size &&
                  fseek(f, (long)a7_off, SEEK_SET) == 0 && fread(&arm7[0], 1, a7_size, f) == a7_size;
        fclose(f);
        if (!ok) throw Stop(path + " ends before its programs do");
        Sha1 code;
        code.update(&raw[0], raw.size());
        code.update(&arm7[0], arm7.size());
        codeSha = code.hex();
        /* the module parameters: autoload list start and end, autoload data start, bss
         * start and end, the end of the compressed image (0: not compressed), the SDK
         * version, then the mark */
        Bytes::iterator at = std::search(raw.begin(), raw.end(), mark, mark + 4);
        size_t mk = at - raw.begin();
        if (at == raw.end() || mk < 0x1C || mk % 4) throw Stop(path + ": no ARM9 module parameters");
        size_t params = mk - 0x1C;
        unsigned ls = rd32(raw, params), le = rd32(raw, params + 4), src = rd32(raw, params + 8), comp_end = rd32(raw, params + 0x14);
        Bytes all = raw;
        if (comp_end) {
            if (comp_end < a9_base || comp_end - a9_base > raw.size()) throw Stop(path + ": the ARM9 program's compressed end is outside it");
            all = blz_decompress(Bytes(raw.begin(), raw.begin() + (comp_end - a9_base)));
            if (params + 0x18 > all.size()) throw Stop(path + ": the ARM9 program is shorter than its parameters");
            memset(&all[params + 0x14], 0, 4); /* as dsd leaves it: decompressed */
        }
        if (ls < a9_base || le < ls || src < a9_base || src - a9_base > all.size()) throw Stop(path + ": the ARM9's autoload list is outside it");
        bool found = false;
        size_t p = ls - a9_base, data = src - a9_base;
        while (p < le - a9_base) {
            unsigned dst = rd32(all, p), size = rd32(all, p + 4);
            if (data + size > all.size()) throw Stop(path + ": an ARM9 autoload block is outside the program");
            if (dst == 0x01FF8000) itcm.assign(all.begin() + data, all.begin() + data + size), found = true;
            data += size;
            p += 12;
        }
        if (!found) throw Stop(path + ": no ITCM block in the ARM9's autoload list");
        arm9.assign(all.begin(), all.begin() + (src - a9_base));
    }

    /* ---- recomp.py ---- */

    /* flag_sets: the functions that return flags to their callers or read those they are
     * entered with, and where V is read across such a hand-over, over all of the CPU's code */
    void flag_sets(int cpu, Image &img, std::vector<Func> funcs)
    {
        const int ROUNDS = 7;
        std::unordered_set<A> entries;
        std::vector<FuncGen *> gens;
        struct Free {
            std::vector<FuncGen *> &v;
            ~Free()
            {
                for (size_t i = 0; i < v.size(); i++) delete v[i];
            }
        } freeGens = {gens};
        (void)freeGens;
        for (size_t i = 0; i < funcs.size(); i++) entries.insert(funcs[i].addr);
        std::sort(funcs.begin(), funcs.end());
        for (size_t i = 0; i < funcs.size(); i++) {
            const Func &f = funcs[i];
            FuncGen *gen = new FuncGen(cpu, &img, &entries, f.addr, f.thumb, f.hasSize && f.size, f.addr + f.size);
            gens.push_back(gen);
            gen->run();
            step((long long)i + 1, (long long)funcs.size() * (1 + ROUNDS));
        }
        g.V_ALL = false;
        g.V_IND_IN = false;
        std::vector<Key> taken;
        for (size_t p = 0; p < img.parts.size(); p++) {
            const Part &part = img.parts[p];
            for (size_t off = 0; off + 4 <= part.len; off += 4) {
                const unsigned char *d = part.data + off;
                A w = (A)(d[0] | (d[1] << 8) | (d[2] << 16) | ((unsigned)d[3] << 24)) & ~1ll;
                if (entries.count(w) && g.V_TAKEN.insert(key(cpu, w)).second) taken.push_back(key(cpu, w));
            }
        }
        size_t tails = 0;
        for (int rounds = 0;;) {
            g.FLAG_VIOLATIONS.clear();
            size_t in0 = g.V_IN.size(), ret0 = g.V_RET.size(), thru0 = g.V_THRU.size();
            bool all0 = g.V_ALL, ind0 = g.V_IND_IN;
            for (size_t i = 0; i < gens.size(); i++) {
                gens[i]->fuse_flags(false);
                if (i % 64 == 0)
                    step((long long)gens.size() * (1 + (rounds < ROUNDS - 1 ? rounds : ROUNDS - 1)) + (long long)i,
                         (long long)gens.size() * (1 + ROUNDS));
            }
            if (g.V_ALL) g.V_RET.insert(taken.begin(), taken.end());
            g.V_IND_IN = false;
            for (size_t i = 0; i < taken.size(); i++)
                if (g.V_IN.count(taken[i])) g.V_IND_IN = true;
            for (bool grew = true; grew;) {
                grew = false;
                for (std::set<std::pair<int, std::pair<A, A> > >::const_iterator t = g.V_TAIL.begin(); t != g.V_TAIL.end(); ++t) {
                    if (t->first == cpu && g.V_RET.count(key(cpu, t->second.first)) && !g.V_RET.count(key(cpu, t->second.second))) {
                        g.V_RET.insert(key(cpu, t->second.second));
                        grew = true;
                    }
                }
            }
            (void)tails;
            rounds++;
            if (g.FLAG_VIOLATIONS.empty() && g.V_IN.size() == in0 && g.V_RET.size() == ret0 && g.V_THRU.size() == thru0 &&
                g.V_ALL == all0 && g.V_IND_IN == ind0)
                break;
            for (size_t i = 0; i < g.FLAG_VIOLATIONS.size(); i++) {
                const Violation &v = g.FLAG_VIOLATIONS[i];
                if (!v.entry && !v.hasFn)
                    throw Stop("flags are read after a call through a pointer, at " + X8(v.at) + ": this is not the code the translator was made for");
            }
            for (size_t i = 0; i < g.FLAG_VIOLATIONS.size(); i++) {
                const Violation &v = g.FLAG_VIOLATIONS[i];
                if (v.entry) g.FLAG_ENTRY[key(v.cpu, v.fn)] |= v.flags;
                else g.FLAG_RET.insert(key(v.cpu, v.fn));
            }
        }
        g.FLAG_VIOLATIONS.clear();
    }

    /* write_out: the CPU's translated functions, 150 a file, and its headers and table */
    std::vector<std::string> write_out(int cpu, Image &img, std::vector<Func> funcs)
    {
        const size_t FUNCS_PER_FILE = 150;
        std::string up = F("R%d", cpu), low = F("r%d", cpu);
        std::unordered_set<A> entries;
        std::vector<std::string> problems, files;
        for (size_t i = 0; i < funcs.size(); i++) entries.insert(funcs[i].addr);
        std::sort(funcs.begin(), funcs.end());
        for (size_t at = 0; at < funcs.size(); at += FUNCS_PER_FILE) {
            std::string text = "#include \"rt.h\"\n#include \"" + low + "_decls.h\"\n\n";
            for (size_t i = at; i < funcs.size() && i < at + FUNCS_PER_FILE; i++) {
                const Func &f = funcs[i];
                step((long long)i + 1, (long long)funcs.size());
                FuncGen gen(cpu, &img, &entries, f.addr, f.thumb, f.hasSize && f.size, f.addr + f.size);
                Lines body = gen.emit(gen.name_of(f.addr));
                text += "/* " + f.name + (f.thumb ? " (thumb) */\n" : " (arm) */\n");
                for (size_t k = 0; k < body.size(); k++) text += body[k], text += '\n';
                text += '\n';
                for (size_t k = 0; k < gen.problems.size(); k++) problems.push_back(f.name + " " + gen.problems[k]);
            }
            std::string name = F("%s_%03d.c", low.c_str(), (int)(at / FUNCS_PER_FILE));
            write(name.c_str(), text);
            files.push_back(name);
        }
        std::vector<std::string> decls, tab;
        decls.push_back("#ifndef " + up + "_DECLS_H");
        decls.push_back("#define " + up + "_DECLS_H");
        decls.push_back("#include \"rt.h\"");
        for (size_t i = 0; i < funcs.size(); i++) decls.push_back("u32 " + up + "_" + X8(funcs[i].addr) + "(Cpu *c) RT_FN_ATTR;");
        decls.push_back("#include \"" + low + "_blk.h\"");
        decls.push_back("#endif");
        write_lines((low + "_blk.h").c_str(), block_helpers(up[1]));
        write((low + "_blk.c").c_str(), "#include \"rt.h\"\n#define RT_BLK_DEFINE\n#include \"" + low + "_decls.h\"\n");
        files.push_back(low + "_blk.c");
        write_lines((low + "_decls.h").c_str(), decls);
        tab.push_back("#include \"rt.h\"");
        tab.push_back("#include \"" + low + "_decls.h\"");
        tab.push_back("const RtFunc " + low + "_funcs[] = {");
        for (size_t i = 0; i < funcs.size(); i++)
            tab.push_back("    { 0x" + X8(funcs[i].addr) + "u, " + up + "_" + X8(funcs[i].addr) + ", \"" + funcs[i].name + "\", " +
                          (funcs[i].thumb ? "1" : "0") + " },");
        tab.push_back("};");
        tab.push_back(F("const int %s_func_count = %d;", low.c_str(), (int)funcs.size()));
        write_lines((low + "_table.c").c_str(), tab);
        write_lines((low + "_problems.txt").c_str(), problems);
        return files;
    }

    /* arm7_setup: the ARM7's image and its autoload blocks */
    Image arm7_setup(std::vector<Part> &parts)
    {
        const A base = 0x02380000, params = 0x023802AC;
        if (arm7.size() < (size_t)(params - base) + 12) throw Stop("the ARM7 program is shorter than its parameters");
        A ls = rd32(arm7, (size_t)(params - base)), le = rd32(arm7, (size_t)(params - base) + 4), src = rd32(arm7, (size_t)(params - base) + 8);
        if (src < base || (size_t)(src - base) > arm7.size() || ls < base || le < ls) throw Stop("the ARM7's autoload list is outside it");
        Part main = {base, &arm7[0], (size_t)(src - base)};
        parts.push_back(main);
        for (A a = ls; a < le; a += 12) {
            A dst = rd32(arm7, (size_t)(a - base)), size = rd32(arm7, (size_t)(a - base) + 4);
            size_t from = (size_t)(src - base), avail = from <= arm7.size() ? arm7.size() - from : 0;
            Part part = {dst, arm7.empty() ? NULL : &arm7[0] + (from <= arm7.size() ? from : arm7.size()),
                         (size_t)size < avail ? (size_t)size : avail};
            parts.push_back(part);
            src += size;
        }
        return Image(parts);
    }

    /* discover_arm7: recursive descent from roots plus prologue-checked pointers */
    std::map<A, bool> discover_arm7(Image &img, const std::vector<Part> &parts)
    {
        static const char *const bad[6] = {"undefined", "lone", "outside image", "label without code", "test op without S",
                                           "computed jump"};
        std::map<A, bool> entries;
        std::unordered_set<A> entrySet, done, covered;
        std::set<A> thumb_cands, arm_cands;
        entries[0x02380000] = false, entries[0x037F8000] = false, entries[0x037FB94C] = false;
        for (size_t p = 0; p < parts.size(); p++) {
            for (size_t off = 0; off + 4 <= parts[p].len; off += 4) {
                const unsigned char *d = parts[p].data + off;
                A v = d[0] | (d[1] << 8) | (d[2] << 16) | ((unsigned)d[3] << 24);
                bool in_code = false;
                for (size_t q = 0; q < parts.size(); q++)
                    if (parts[q].base <= (v & ~1ll) && (v & ~1ll) < parts[q].base + (A)parts[q].len) in_code = true;
                if (!in_code) continue;
                if (v & 1) {
                    thumb_cands.insert(v - 1);
                } else if ((v & 3) == 0) {
                    unsigned ww;
                    if (!img.u32(v, &ww)) continue;
                    if ((ww & 0xFFFF4000) == 0xE92D4000) entries.insert(std::make_pair(v, false));
                    else arm_cands.insert(v);
                }
            }
        }
        for (int pass = 0; pass < 2; pass++) {
            /* fixpoint */
            for (bool changed = true; changed;) {
                changed = false;
                std::vector<std::pair<A, bool> > now(entries.begin(), entries.end());
                for (size_t i = 0; i < now.size(); i++) {
                    A e = now[i].first;
                    if (done.count(e)) continue;
                    done.insert(e);
                    entrySet.clear();
                    for (std::map<A, bool>::const_iterator x = entries.begin(); x != entries.end(); ++x) entrySet.insert(x->first);
                    FuncGen gen(7, &img, &entrySet, e, entries[e]);
                    gen.run();
                    for (std::map<A, Insn>::const_iterator x = gen.insns.begin(); x != gen.insns.end(); ++x) covered.insert(x->first);
                    for (size_t k = 0; k < gen.unknown_calls.size(); k++) {
                        if (!entries.count(gen.unknown_calls[k].first)) {
                            entries[gen.unknown_calls[k].first] = gen.unknown_calls[k].second;
                            changed = true;
                        }
                    }
                }
            }
            if (pass == 1) break;
            /* the candidates by address, ARM before Thumb at the same one */
            std::vector<std::pair<A, bool> > cands;
            for (std::set<A>::const_iterator x = thumb_cands.begin(); x != thumb_cands.end(); ++x) cands.push_back(std::make_pair(*x, true));
            for (std::set<A>::const_iterator x = arm_cands.begin(); x != arm_cands.end(); ++x) cands.push_back(std::make_pair(*x, false));
            std::sort(cands.begin(), cands.end());
            for (size_t i = 0; i < cands.size(); i++) {
                A cnd = cands[i].first;
                if (entries.count(cnd) || covered.count(cnd)) continue;
                entrySet.clear();
                for (std::map<A, bool>::const_iterator x = entries.begin(); x != entries.end(); ++x) entrySet.insert(x->first);
                FuncGen gen(7, &img, &entrySet, cnd, cands[i].second);
                gen.run();
                bool reject = false;
                for (size_t k = 0; k < gen.problems.size() && !reject; k++)
                    for (int b = 0; b < 6; b++)
                        if (has(gen.problems[k], bad[b])) reject = true;
                for (std::map<A, Insn>::const_iterator x = gen.insns.begin(); x != gen.insns.end() && !reject; ++x)
                    if (covered.count(x->first)) reject = true;
                if (reject) continue;
                entries[cnd] = cands[i].second;
                for (std::map<A, Insn>::const_iterator x = gen.insns.begin(); x != gen.insns.end(); ++x) covered.insert(x->first);
            }
        }
        return entries;
    }

    /* translate: the whole translation into outDir */
    std::string run(const std::string &rom, const std::string &dataDir)
    {
        G = &g;
        make_dirs(outDir);
        rom_code(rom);

        /* arm9_setup, with a release's function list */
        std::vector<Func> f9;
        std::vector<std::string> lines = read_lines(path_join(dataDir, "funcs9.txt"));
        for (size_t i = 0; i < lines.size(); i++) {
            std::vector<std::string> w = split(lines[i]);
            if (w.size() < 4) continue;
            Func f = {(A)strtoull(w[0].c_str(), NULL, 16), w[1] == "thumb", w[2] != "-", 0, w[3]};
            if (f.hasSize) f.size = (A)strtoull(w[2].c_str(), NULL, 16);
            f9.push_back(f);
        }
        if (f9.empty()) throw Stop("no function list in " + dataDir);

        std::vector<Part> parts9;
        Part p9 = {0x02000000, arm9.empty() ? NULL : &arm9[0], arm9.size()}, pi = {0x01FF8000, itcm.empty() ? NULL : &itcm[0], itcm.size()};
        parts9.push_back(p9), parts9.push_back(pi);
        Image img9(parts9);

        /* load_hooks: the places where the translated code calls the runtime's tv layer */
        lines = read_lines(path_join(dataDir, "hooks.txt"));
        for (size_t i = 0; i < lines.size(); i++) {
            std::vector<std::string> w = split(lines[i].substr(0, lines[i].find('#')));
            std::vector<A> at;
            if (w.empty()) continue;
            for (size_t k = 1; k < w.size(); k++) {
                char *end = NULL;
                at.push_back((A)strtoull(w[k].c_str(), &end, 16));
                if (end == w[k].c_str() || *end != 0) at.clear(), k = w.size();
            }
            if ((w[0] != "hook" && w[0] != "patch") || at.empty() || (w[0] == "hook" && at.size() != 1))
                throw Stop("hooks.txt: expected hook ADDR or patch ADDR EXIT... in: " + lines[i]);
            if (w[0] == "hook") G->HOST_HOOKS.insert(key(9, at[0]));
            else G->PATCHES[key(9, at[0])] = std::vector<A>(at.begin() + 1, at.end());
        }

        /* load_variant: what the function list does not say about a patched image */
        if (file_exists(path_join(dataDir, "variants.txt"))) {
            bool want = false;
            lines = read_lines(path_join(dataDir, "variants.txt"));
            for (size_t i = 0; i < lines.size(); i++) {
                std::vector<std::string> w = split(lines[i].substr(0, lines[i].find('#')));
                if (w.empty()) continue;
                if (w[0] == "code" && w.size() == 2) {
                    std::string h = w[1];
                    for (size_t k = 0; k < h.size(); k++) h[k] = (char)tolower((unsigned char)h[k]);
                    want = h == codeSha;
                } else if (w[0] == "name") {
                    /* for the launcher */
                } else if (w[0] == "range" && w.size() == 4) {
                    if (want)
                        G->EXTRA_CODE[key(9, (A)strtoull(w[1].c_str(), NULL, 16))].push_back(
                            std::make_pair((A)strtoull(w[2].c_str(), NULL, 16), (A)strtoull(w[3].c_str(), NULL, 16)));
                } else {
                    throw Stop("variants.txt: expected code SHA1, name TEXT or range FUNC AT SIZE in: " + lines[i]);
                }
            }
        }

        stage(0.68, "Reading the game's code");
        flag_sets(9, img9, f9);
        stage(0.21, "Translating the game's code");
        std::vector<std::string> files = write_out(9, img9, f9);

        std::vector<Part> parts7;
        Image img7 = arm7_setup(parts7);
        std::map<A, bool> ent7 = discover_arm7(img7, parts7);
        std::vector<Func> f7;
        for (std::map<A, bool>::const_iterator e = ent7.begin(); e != ent7.end(); ++e) {
            Func f = {e->first, e->second, false, 0, F("arm7_%08x", (unsigned)e->first)};
            f7.push_back(f);
        }
        stage(0.09, "Reading the sound processor's code");
        flag_sets(7, img7, f7);
        stage(0.02, "Translating the sound processor's code");
        std::vector<std::string> files7 = write_out(7, img7, f7);
        files.insert(files.end(), files7.begin(), files7.end());
        files.push_back("r9_table.c"), files.push_back("r7_table.c");
        write_lines("sources.txt", files);
        step(1, 1);

        /* build_game.py's c_hash: the files of sources.txt, in its order, and the headers */
        static const char *const headers[4] = {"r9_decls.h", "r9_blk.h", "r7_decls.h", "r7_blk.h"};
        Sha1 sha;
        for (int i = 0; i < 4; i++) files.push_back(headers[i]);
        for (size_t i = 0; i < files.size(); i++) {
            const std::string &c = written[files[i]];
            sha.update(files[i].c_str(), files[i].size() + 1);
            sha.update(c.data(), c.size());
        }
        return sha.hex();
    }
};

} /* namespace */

extern "C" int rh_translate(const char *rom, const char *dataDir, const char *outDir, RhTranslateProgress progress, void *user,
                            volatile int *cancel, char cHash[41], char *err, size_t errSize)
{
    Translation *t = new Translation();
    int ok = 0;
    t->outDir = outDir;
    t->progress = progress;
    t->user = user;
    t->cancel = cancel;
    if (err != NULL && errSize > 0) err[0] = '\0';
    try {
        std::string hash = t->run(rom, dataDir);
        if (cHash != NULL) snprintf(cHash, 41, "%s", hash.c_str());
        ok = 1;
    } catch (const Cancelled &) {
        if (err != NULL) snprintf(err, errSize, "Cancelled.");
    } catch (const std::exception &e) {
        if (err != NULL) snprintf(err, errSize, "%s", e.what());
    }
    G = NULL;
    delete t;
    return ok;
}

#ifdef RH_TRANSLATE_MAIN
/* rh_translate ROM DATADIR OUTDIR: runs the translation alone, to compare with recomp.py's. */
static void show(void *user, int permille, const char *text)
{
    (void)user;
    if (permille % 100 == 0) fprintf(stderr, "%3d%% %s\n", permille / 10, text);
}

int main(int argc, char **argv)
{
    char hash[41], err[512];
    if (argc != 4) {
        fprintf(stderr, "usage: %s ROM DATADIR OUTDIR\n", argv[0]);
        return 2;
    }
    if (!rh_translate(argv[1], argv[2], argv[3], show, NULL, NULL, hash, err, sizeof err)) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    printf("%s\n", hash);
    return 0;
}
#endif
