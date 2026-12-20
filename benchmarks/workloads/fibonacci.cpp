#include <cstdlib>
#include <iostream>

int fib(int value) {
    if (value < 2) return value;
    return fib(value - 1) + fib(value - 2);
}

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    std::cout << fib(std::atoi(argv[1])) << '\n';
}
