#include "cli.hpp"

namespace {
void usage() {
    std::cerr << "Usage: fsctl IMAGE COMMAND [ARGS]\n"
        "  mkdir PATH                 create one directory\n"
        "  put HOST_FILE FS_PATH      atomically create/replace a file\n"
        "  get FS_PATH HOST_FILE      export file bytes\n"
        "  ls PATH                    list a directory\n"
        "  rm PATH                    remove file or empty directory\n"
        "  stat                       space/cache statistics\n"
        "  sync                       flush image\n"
        "  check                      read-only consistency check\n"
        "  inspect                    offline check + full image SHA-256\n"
        "  cache-bench [ROUNDS]        cold-cache replay of a fixed dataset\n"
        "All commands require the server to release its image lock first.\n";
}
}
int main(int raw_argc, char** raw_argv) {
    using namespace oslab::fs;
    try {
        cli::Arguments arguments(raw_argc, raw_argv);
        const int argc = arguments.count();
        char** argv = arguments.values();
        if (argc < 3) { usage(); return 2; }
        const std::string command = argv[2];
        auto arity = [&](int n) {
            if (argc != n) throw FsError(ErrorCode::invalid_argument, "wrong argument count");
        };
        if (command == "inspect") {
            arity(3);
            const auto info = FileSystem::inspect_image(argv[1]);
            std::cout << "format_version=" << info.format_version << "\nblock_size=" << info.block_size
                      << "\ninodes=" << info.inode_count << "\ncapacity_bytes=" << info.capacity_bytes
                      << "\nsha256=" << info.sha256 << '\n';
            return 0;
        }
        const bool readonly = command == "ls" || command == "get" || command == "stat" || command == "check";
        FileSystem fs(argv[1], {64, readonly});
        if (command == "mkdir") { arity(4); fs.mkdir(argv[3]); }
        else if (command == "put") { arity(5); fs.write_atomic(argv[4], cli::load(argv[3])); }
        else if (command == "get") { arity(5); cli::save(argv[4], fs.read(argv[3])); }
        else if (command == "ls") {
            arity(4);
            for (const auto& e : fs.list(argv[3]))
                std::cout << (e.type == NodeType::directory ? "dir\t" : "file\t")
                          << e.inode << '\t' << e.size << '\t' << e.name << '\n';
        } else if (command == "rm") { arity(4); fs.remove(argv[3]); }
        else if (command == "sync") { arity(3); fs.sync(); }
        else if (command == "stat") {
            arity(3); const auto s = fs.stats();
            std::cout << "capacity_bytes=" << s.capacity_bytes << "\nblock_size=" << s.block_size
                      << "\nfree_data_blocks=" << s.free_data_blocks << "\ndata_blocks=" << s.data_blocks
                      << "\nfree_inodes=" << s.free_inodes << "\nmax_file_bytes=" << s.max_file_bytes << '\n';
        } else if (command == "check") {
            arity(3); const auto report = fs.check();
            for (const auto& issue : report.issues) std::cerr << issue << '\n';
            if (!report.ok()) return 1;
            std::cout << "OK: directory, inode and block allocation consistency\n";
        } else if (command == "cache-bench") {
            if (argc != 3 && argc != 4) throw FsError(ErrorCode::invalid_argument, "wrong argument count");
            const auto rounds = argc == 4 ? cli::number(argv[3]) : 3;
            if (!rounds || rounds > 10000) throw FsError(ErrorCode::invalid_argument, "rounds must be 1..10000");
            const std::string base = "/cache-bench";
            const auto root = fs.list("/");
            if (std::any_of(root.begin(), root.end(), [&](const auto& e) { return e.name == "cache-bench"; }))
                throw FsError(ErrorCode::already_exists, "cache-bench dataset path already exists; use a fresh test image");
            fs.mkdir(base);
            for (int i = 0; i < 24; ++i) fs.write_atomic(base+"/"+std::to_string(i), Bytes(4096, static_cast<std::uint8_t>(i)));
            std::cout << "round,capacity,hits,misses,hit_rate\n";
            for (std::uint64_t round = 1; round <= rounds; ++round) {
                for (const std::size_t capacity : {0U,16U,64U,256U}) {
                    fs.set_cache_capacity(capacity);
                    // Identical trace each time: repeated hot set + larger scan.
                    for (int pass = 0; pass < 12; ++pass) {
                        for (int i = 0; i < 8; ++i) (void)fs.read(base+"/"+std::to_string(i));
                        if (pass % 3 == 0)
                            for (int i = 8; i < 24; ++i) (void)fs.read(base+"/"+std::to_string(i));
                    }
                    const auto s = fs.stats().cache;
                    std::cout << round << ',' << capacity << ',' << s.hits << ',' << s.misses << ',' << s.hit_rate() << '\n';
                }
            }
            // The dataset is retained for inspection; run on a disposable image.
        } else { usage(); return 2; }
        fs.close();
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
