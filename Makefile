# Rolang compiler interface
CXX ?= c++
AR ?= ar
CXXFLAGS ?= -std=c++17 -Wall -Wextra -Wpedantic -O2
SEMANTIC_SOURCES := $(wildcard src/semantic/*.cpp)
SEMANTIC_HEADERS := $(wildcard src/semantic/*.hpp)
IR_SOURCES := $(wildcard src/ir/*.cpp)
IR_HEADERS := $(wildcard src/ir/*.hpp)
NATIVE_RUNTIME_LIBRARY := build/librolang_native_runtime.a
NATIVE_RUNTIME_OBJECTS := build/src/native/native_runtime.o build/src/backend.o
NATIVE_SOURCES := $(filter-out src/native/native_runtime.cpp,$(wildcard src/native/*.cpp))
NATIVE_HEADERS := $(wildcard src/native/*.hpp)
CPP_SOURCES := src/main.cpp src/frontend.cpp src/backend.cpp $(SEMANTIC_SOURCES) $(IR_SOURCES) $(NATIVE_SOURCES)
CPP_OBJECTS := $(patsubst %.cpp,build/%.o,$(CPP_SOURCES))
TARGET := build/rolang
SEMANTIC_TEST_TARGET := build/semantic_tests
RUNTIME_TEST_TARGET := build/runtime_tests
IR_TEST_TARGET := build/ir_tests
IR_INTERPRETER_TEST_TARGET := build/ir_interpreter_tests
IR_OPTIMIZER_TEST_TARGET := build/ir_optimizer_tests
IR_BYTECODE_BACKEND_TEST_TARGET := build/ir_bytecode_backend_tests
NATIVE_BACKEND_TEST_TARGET := build/native_backend_tests
ENGINE_BENCHMARK_TARGET := build/engine_benchmark
SEMANTIC_TEST_OBJECTS := \
	build/tests/semantic_tests.o \
	build/src/frontend.o \
	$(patsubst src/semantic/%.cpp,build/src/semantic/%.o,$(SEMANTIC_SOURCES))
RUNTIME_TEST_OBJECTS := build/tests/runtime_tests.o build/src/frontend.o build/src/backend.o
IR_TEST_OBJECTS := \
	build/tests/ir_tests.o \
	build/src/frontend.o \
	build/src/backend.o \
	$(patsubst src/semantic/%.cpp,build/src/semantic/%.o,$(SEMANTIC_SOURCES)) \
	$(patsubst src/ir/%.cpp,build/src/ir/%.o,$(IR_SOURCES))
IR_INTERPRETER_TEST_OBJECTS := \
	build/tests/ir_interpreter_tests.o \
	build/src/frontend.o \
	build/src/backend.o \
	$(patsubst src/semantic/%.cpp,build/src/semantic/%.o,$(SEMANTIC_SOURCES)) \
	$(patsubst src/ir/%.cpp,build/src/ir/%.o,$(IR_SOURCES))
IR_OPTIMIZER_TEST_OBJECTS := \
	build/tests/ir_optimizer_tests.o \
	build/src/frontend.o \
	build/src/backend.o \
	$(patsubst src/semantic/%.cpp,build/src/semantic/%.o,$(SEMANTIC_SOURCES)) \
	$(patsubst src/ir/%.cpp,build/src/ir/%.o,$(IR_SOURCES))
IR_BYTECODE_BACKEND_TEST_OBJECTS := \
	build/tests/ir_bytecode_backend_tests.o \
	build/src/frontend.o \
	build/src/backend.o \
	$(patsubst src/semantic/%.cpp,build/src/semantic/%.o,$(SEMANTIC_SOURCES)) \
	$(patsubst src/ir/%.cpp,build/src/ir/%.o,$(IR_SOURCES))
NATIVE_BACKEND_TEST_OBJECTS := \
	build/tests/native_backend_tests.o \
	build/src/frontend.o \
	build/src/backend.o \
	build/src/native/native_runtime.o \
	$(patsubst src/semantic/%.cpp,build/src/semantic/%.o,$(SEMANTIC_SOURCES)) \
	$(patsubst src/ir/%.cpp,build/src/ir/%.o,$(IR_SOURCES)) \
	$(patsubst src/native/%.cpp,build/src/native/%.o,$(NATIVE_SOURCES))
ENGINE_BENCHMARK_OBJECTS := \
	build/benchmarks/engine_benchmark.o \
	build/src/frontend.o \
	build/src/backend.o \
	$(patsubst src/semantic/%.cpp,build/src/semantic/%.o,$(SEMANTIC_SOURCES)) \
	$(patsubst src/ir/%.cpp,build/src/ir/%.o,$(IR_SOURCES))

.PHONY: all clean test benchmark benchmark-config
BENCHMARK_ARGS ?=
all: $(TARGET) $(NATIVE_RUNTIME_LIBRARY)

$(TARGET): $(CPP_OBJECTS) | $(NATIVE_RUNTIME_LIBRARY)
	$(CXX) $(CXXFLAGS) -Isrc $(CPP_OBJECTS) -o $@

$(NATIVE_RUNTIME_LIBRARY): $(NATIVE_RUNTIME_OBJECTS)
	$(AR) rcs $@ $^

$(SEMANTIC_TEST_TARGET): $(SEMANTIC_TEST_OBJECTS)
	$(CXX) $(CXXFLAGS) -Isrc $(SEMANTIC_TEST_OBJECTS) -o $@

$(RUNTIME_TEST_TARGET): $(RUNTIME_TEST_OBJECTS)
	$(CXX) $(CXXFLAGS) -Isrc $(RUNTIME_TEST_OBJECTS) -o $@

$(IR_TEST_TARGET): $(IR_TEST_OBJECTS)
	$(CXX) $(CXXFLAGS) -Isrc $(IR_TEST_OBJECTS) -o $@

$(IR_INTERPRETER_TEST_TARGET): $(IR_INTERPRETER_TEST_OBJECTS)
	$(CXX) $(CXXFLAGS) -Isrc $(IR_INTERPRETER_TEST_OBJECTS) -o $@

$(IR_OPTIMIZER_TEST_TARGET): $(IR_OPTIMIZER_TEST_OBJECTS)
	$(CXX) $(CXXFLAGS) -Isrc $(IR_OPTIMIZER_TEST_OBJECTS) -o $@

$(IR_BYTECODE_BACKEND_TEST_TARGET): $(IR_BYTECODE_BACKEND_TEST_OBJECTS)
	$(CXX) $(CXXFLAGS) -Isrc $(IR_BYTECODE_BACKEND_TEST_OBJECTS) -o $@

$(NATIVE_BACKEND_TEST_TARGET): $(NATIVE_BACKEND_TEST_OBJECTS) | $(NATIVE_RUNTIME_LIBRARY)
	$(CXX) $(CXXFLAGS) -Isrc $(NATIVE_BACKEND_TEST_OBJECTS) -o $@

$(ENGINE_BENCHMARK_TARGET): $(ENGINE_BENCHMARK_OBJECTS)
	$(CXX) $(CXXFLAGS) -Isrc $(ENGINE_BENCHMARK_OBJECTS) -o $@

build/%.o: %.cpp src/frontend.hpp src/backend.hpp $(SEMANTIC_HEADERS) $(IR_HEADERS) $(NATIVE_HEADERS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -Isrc -c $< -o $@

clean:
	rm -rf build

test: $(TARGET) $(NATIVE_RUNTIME_LIBRARY) $(SEMANTIC_TEST_TARGET) $(RUNTIME_TEST_TARGET) $(IR_TEST_TARGET) $(IR_INTERPRETER_TEST_TARGET) $(IR_OPTIMIZER_TEST_TARGET) $(IR_BYTECODE_BACKEND_TEST_TARGET) $(NATIVE_BACKEND_TEST_TARGET)
	sh ./tests/smoke.sh ./$(TARGET)
	python3 tests/test_cpp.py ./$(TARGET)
	./$(SEMANTIC_TEST_TARGET)
	./$(RUNTIME_TEST_TARGET)
	./$(IR_TEST_TARGET)
	./$(IR_INTERPRETER_TEST_TARGET)
	./$(IR_OPTIMIZER_TEST_TARGET)
	./$(IR_BYTECODE_BACKEND_TEST_TARGET)
	./$(NATIVE_BACKEND_TEST_TARGET)

benchmark-config:
	@printf 'CXX=%s\nCXXFLAGS=%s\n' '$(CXX)' '$(CXXFLAGS)'

benchmark: $(TARGET) $(NATIVE_RUNTIME_LIBRARY) $(ENGINE_BENCHMARK_TARGET)
	python3 benchmarks/run_benchmarks.py $(BENCHMARK_ARGS)
