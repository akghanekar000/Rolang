#include <cstdint>
#include <cstdlib>
#include <iostream>

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::int64_t count = std::strtoll(argv[1], nullptr, 10);
    std::int64_t total = 0;
    for (std::int64_t index = 0; index < count; ++index) total += index;
    std::cout << total << '\n';
}
