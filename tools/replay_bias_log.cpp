#include "bias/diagnostic_log.hpp"

#include <fstream>
#include <iostream>

int main(int argc, char **argv) {
    try {
        if (argc != 2) throw std::invalid_argument("usage: ebc_replay_bias_log PID_LOG.csv|PID_LOG.jsonl");
        std::ifstream input(argv[1]);
        if (!input) throw std::runtime_error("cannot read requested PID log");
        const auto count = ebc::bias::replay_diagnostics(input);
        std::cout << "Exact PID decision replay matched " << count << " iterations\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
