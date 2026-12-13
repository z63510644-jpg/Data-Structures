CXX      ?= g++
CXXFLAGS ?= -std=c++17 -Wall -Wextra -O2 -MMD -MP

SRC := $(wildcard src/*.cpp)
OBJ := $(SRC:src/%.cpp=build/%.o)
BIN := er_sim

all: $(BIN)

$(BIN): $(OBJ)
	$(CXX) $(CXXFLAGS) -o $@ $(OBJ)

build/%.o: src/%.cpp | build
	$(CXX) $(CXXFLAGS) -c $< -o $@

build:
	mkdir -p build

# silent mode on the professor's sample input, then print the report
run: $(BIN)
	./$(BIN) samples/sample_input.txt output_sample.txt
	@cat output_sample.txt

# one screen per timestep, press Enter to advance
interactive: $(BIN)
	./$(BIN) samples/sample_input.txt output_sample.txt -i

clean:
	rm -rf build $(BIN) output_sample.txt

-include $(OBJ:.o=.d)

.PHONY: all run interactive clean
