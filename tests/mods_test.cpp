// What the mod loader reads from a player's folder, and what it refuses (runtime/mods_file.h):
// descriptions, the list of mods, the disc's file table, paths that try to leave the folder, and
// links, made here in a folder of the test's own. Random damage must never crash it. Then what the
// maker that knows no formats answers (runtime/mods_pack.h).
#include "mods_pack.h"
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <random>

using namespace mods;
namespace fs = std::filesystem;

static int g_bad;
#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); g_bad++; } } while (0)

static void write(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
}
static bool refused(const std::vector<Refused>& v, const std::string& rel, const char* why) {
    for (const Refused& r : v)
        if (r.rel == rel && r.why.find(why) != std::string::npos) return true;
    return false;
}

static void test_description() {
    Description d;
    std::string why;
    CHECK(parse_description("\xEF\xBB\xBF# a comment\r\nName = A mod\r\nversion=1.0\r\n\r\ngame = ABCD01\r\n"
                            "description = one = two\r\nlater = ignored\r\n", d, why));
    CHECK(d.name == "A mod" && d.version == "1.0" && d.game == "ABCD01" && d.text == "one = two" && d.author.empty());
    const auto bad = [&](const std::string& s, const char* part) {
        const bool ok = parse_description(s, d, why);
        return !ok && why.find(part) != std::string::npos;
    };
    CHECK(bad("", "no name"));
    CHECK(bad("name =\n", "no name"));
    CHECK(bad("name = a\nhello\n", "line 2"));
    CHECK(bad("name = a\nname = b\n", "second time"));
    CHECK(bad(std::string("name = a\0b\n", 11), "UTF-8"));
    CHECK(bad("name = \xFF\xFE\n", "UTF-8"));
    CHECK(bad("name = \xC0\xAF\n", "UTF-8"));  // an overlong "/"
    CHECK(bad("name = " + std::string(101, 'a'), "longer than"));
    CHECK(bad("name = a\ngame = ABCD0123\n", "longer than"));
    CHECK(bad("name = a\n" + std::string(70000, '#'), "64 KB"));
    CHECK(parse_description("name = a\x1b[31m\n", d, why) && d.name == "a?[31m");
}

static void test_list() {
    CHECK((split_list(" A mod | b|  | a MOD |c ") == std::vector<std::string>{"A mod", "b", "c"}));
    CHECK(split_list("").empty() && join_list({}).empty());
    CHECK(join_list({"A mod", "b"}) == "A mod | b");
    CHECK(good_folder_name("A mod") && good_folder_name("caf\xC3\xA9"));
    for (const char* s : {"", " a", "a ", "a|b", "a/b", "a\\b", "a\"", "a\nb", "\xFF"}) CHECK(!good_folder_name(s));
}

static void test_paths() {
    for (const char* s : {"a", "a/b.bin", "a..b", "...", "a b/c"}) CHECK(safe_relative(s));
    for (const char* s : {"", "/", "/a", "a/", "a//b", ".", "..", "../a", "a/../b", "a/..", "./a", "C:/a", "C:a", "\\a",
                          "a\\..\\b", "\\\\server\\a", "a\nb"})
        CHECK(!safe_relative(s));
    CHECK(is_code("m.rel") && is_code("a/MAIN.DOL") && !is_code("rel") && !is_code("a.rel/b"));
}

// root{ a, dir{ b, sub{ c } }, d }
static std::vector<uint8_t> table() {
    const std::string names = std::string("a\0dir\0b\0sub\0c\0d\0", 16);
    std::vector<uint8_t> t;
    const auto put = [&](uint32_t v) { for (int s = 24; s >= 0; s -= 8) t.push_back((uint8_t)(v >> s)); };
    const auto entry = [&](uint32_t dir, uint32_t name, uint32_t x, uint32_t y) { put(dir << 24 | name); put(x); put(y); };
    entry(1, 0, 0, 7);
    entry(0, 0, 0x100, 10);
    entry(1, 2, 0, 6);
    entry(0, 6, 0x200, 20);
    entry(1, 8, 2, 6);
    entry(0, 12, 0x300, 30);
    entry(0, 14, 0x400, 40);
    t.insert(t.end(), names.begin(), names.end());
    return t;
}

static void test_table() {
    std::vector<uint8_t> t = table();
    std::vector<DiscFile> f;
    CHECK(read_file_table(t, f) && f.size() == 4);
    CHECK(f[0].path == "a" && f[1].path == "dir/b" && f[2].path == "dir/sub/c" && f[3].path == "d");
    CHECK(f[2].offset == 0x300 && f[2].size == 30 && f[3].entry == 6);
    set_file_table_entry(t, f[2].entry, 0x57058000, 0x12345678);
    CHECK(read_file_table(t, f) && f[2].offset == 0x57058000 && f[2].size == 0x12345678 && f[3].offset == 0x400);
    std::mt19937 rng(1);
    int still = 0;
    for (int i = 0; i < 200000; i++) {
        std::vector<uint8_t> x = table();
        for (int k = 1 + rng() % 4; k > 0; k--) x[rng() % x.size()] = (uint8_t)rng();
        if (rng() % 4 == 0) x.resize(rng() % (x.size() + 1));
        still += read_file_table(x, f);
    }
    printf("200000 damaged file tables, %d still a table\n", still);
}

static void test_paths_on_disc() {
    std::vector<DiscFile> f;
    CHECK(read_file_table(table(), f));
    const DiscPaths paths(f);
    std::string in;
    CHECK(paths.find("a", in) == 0 && in.empty());
    CHECK(paths.find("DIR/Sub/C", in) == 2 && in.empty());
    CHECK(paths.find("dir/B/12/My File.bin", in) == 1 && in == "12/My File.bin");
    CHECK(paths.find("A/1", in) == 0 && in == "1");
    for (const char* s : {"", "dir", "dir/sub", "dir/sub/x", "b", "ab", "x/a"}) CHECK(paths.find(s, in) == -1);
}

static void test_whole_files() {
    std::vector<DiscFile> f;
    CHECK(read_file_table(table(), f));
    const std::vector<Change> changes = {{0, 0, "", 5, "a"}, {0, 1, "3.bin", 6, "dir/b/3.bin"}, {1, 0, "", 7, "a"}, {1, 3, "", 8, "d"},
                                         {1, kNoFile, "", 9, "own/x"}};
    Work w{f, changes, {}, {}, {}, {}, {}, {}};
    make_whole_files(w);
    CHECK(maker() == make_whole_files && !maker_folder());
    CHECK(w.made.size() == 2 && w.made[0].file == 0 && w.made[0].parts[0].of == 2 && made_size(w, w.made[0]) == 7);
    CHECK(w.lost.size() == 1 && w.lost[0].change == 0 && w.lost[0].to == 2 && w.lost[0].place == "a");
    CHECK(w.refused.size() == 2 && w.refused[0].change == 1 && w.refused[1].change == 4 && w.warned.empty());
    CHECK(made_size(w, {0, {{Part::kDisc, 0, 0, 10, {}}, {Part::kBytes, 0, 0, 2, {1, 2}}, {Part::kMod, 3, 1, 7, {}}}}) == 19);
    CHECK(!made_size(w, {0, {{Part::kDisc, 0, 1, 10, {}}}}) && !made_size(w, {0, {{Part::kMod, 9, 0, 1, {}}}}));
    CHECK(!made_size(w, {0, {{Part::kDisc, 0, 0xFFFFFFFF, 2, {}}}}) && !made_size(w, {0, {}}));
}

static void test_folder(const fs::path& root) {
    const fs::path mod = root / "mod";
    write(root / "outside" / "secret.bin", "secret");
    write(mod / "one.bin", "1");
    write(mod / "sub" / "two.bin", "22");
    write(mod / "empty.bin", "");
    std::error_code ec;
#ifdef _WIN32
    // A junction needs no rights, and is the link that is_symlink does not see.
    const std::string cmd = "cmd /c mklink /J \"" + (mod / "junction").string() + "\" \"" + (root / "outside").string() + "\" >nul";
    const bool junction = std::system(cmd.c_str()) == 0;
    CHECK(junction);
#endif
    fs::create_symlink(root / "outside" / "secret.bin", mod / "file_link.bin", ec);
    const bool file_link = !ec;
    fs::create_directory_symlink(root / "outside", mod / "dir_link", ec);
    const bool dir_link = !ec;
    fs::create_symlink(mod / "one.bin", mod / "inside_link.bin", ec);
    if (!file_link) printf("note: symbolic links could not be made here, so they were not tested\n");

    std::vector<Found> found;
    std::vector<Refused> no;
    list_files(mod, found, no);
    CHECK(found.size() == 3 && found[0].rel == "empty.bin" && found[1].rel == "one.bin" && found[2].rel == "sub/two.bin");
    CHECK(found[0].size == 0 && found[2].size == 2);
    if (file_link) CHECK(refused(no, "file_link.bin", "link") && refused(no, "inside_link.bin", "link"));
    if (dir_link) CHECK(refused(no, "dir_link", "link"));
#ifdef _WIN32
    CHECK(refused(no, "junction", "link") && !is_own_place(mod / "junction"));
#endif
    CHECK(is_own_place(mod) && is_own_place(mod / "sub") && !is_own_place(mod / "none"));

    found.clear();
    no.clear();
    list_files(root / "none", found, no);
    CHECK(found.empty() && no.size() == 1);
}

int main() {
    test_description();
    test_list();
    test_paths();
    test_table();
    test_paths_on_disc();
    test_whole_files();
    std::error_code ec;
    const fs::path root = fs::absolute("mods_test_folder");
    fs::remove_all(root, ec);  // removes a link, not what it points to
    test_folder(root);
    fs::remove_all(root, ec);
    printf(g_bad ? "%d FAILED\n" : "all passed\n", g_bad);
    return g_bad != 0;
}
