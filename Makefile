CXX      ?= g++
CXXFLAGS ?= -std=c++17 -Wall -Wextra -pedantic -O2
LDFLAGS  += -pthread

gateway: src/main.cpp logger.hpp
	$(CXX) $(CXXFLAGS) -I. -o $@ src/main.cpp $(LDFLAGS)