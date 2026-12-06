#include "blackbox/cli/cli.hpp"

#include <exception>
#include <iostream>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    try {
        std::vector<std::string> args;
        for (int i = 1; i < argc; ++i) {
            args.emplace_back(argv[i]);
        }
        const int status = blackbox::cli::run(args, blackbox::cli::Streams{std::cin, std::cout, std::cerr});
        std::cout.flush();
        return status;
    } catch (const std::exception& error) {
        std::cerr << "blackbox: internal error: " << error.what() << '\n';
    } catch (...) {
        std::cerr << "blackbox: internal error\n";
    }
    return blackbox::cli::kExitFailure;
}
