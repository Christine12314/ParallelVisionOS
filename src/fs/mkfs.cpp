#include "cli.hpp"

int main(int raw_argc, char** raw_argv) {
    using namespace oslab::fs;
    try {
        cli::Arguments arguments(raw_argc, raw_argv);
        const int argc = arguments.count();
        char** argv = arguments.values();
        if (argc < 2 || argc > 4) {
            std::cerr << "Usage: mkfs IMAGE [CAPACITY_MIB=512] [INODES=4096]\n"
                         "Creates a new image; existing files are never overwritten.\n";
            return 2;
        }
        FormatOptions o;
        if (argc >= 3) {
            const auto mib = cli::number(argv[2]);
            if (mib > std::numeric_limits<std::uint64_t>::max() / (1024 * 1024))
                throw FsError(ErrorCode::invalid_argument, "capacity overflow");
            o.capacity_bytes = mib * 1024 * 1024;
        }
        if (argc >= 4) {
            const auto count = cli::number(argv[3]);
            if (count > std::numeric_limits<std::uint32_t>::max())
                throw FsError(ErrorCode::invalid_argument, "inode count overflow");
            o.inode_count = static_cast<std::uint32_t>(count);
        }
        FileSystem::format(argv[1], o);
        std::cout << "Formatted " << o.capacity_bytes << " bytes; block_size=4096; inodes=" << o.inode_count << '\n';
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}

