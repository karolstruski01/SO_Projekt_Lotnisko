CXX = g++
CXXFLAGS = -Wall -Wextra -std=c++17 -Iinclude

BUILD_DIR = build
COMMON_SRCS = src/config.cpp src/ipc_helpers.cpp
COMMON_OBJS = $(BUILD_DIR)/config.o $(BUILD_DIR)/ipc_helpers.o
HEADERS = include/config.hpp include/ipc_common.hpp include/ipc_helpers.hpp

# Kolejne procesy będziemy tu dopisywać po kolei w Etapie 6:
# lotnisko kontroler przyloty samolot obsluga_naziemna pasazer zarzadca
TARGETS = lotnisko kontroler samolot przyloty obsluga_naziemna

.PHONY: all clean

all: $(TARGETS)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/config.o: src/config.cpp include/config.hpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -c src/config.cpp -o $@

$(BUILD_DIR)/ipc_helpers.o: src/ipc_helpers.cpp $(HEADERS) | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -c src/ipc_helpers.cpp -o $@

lotnisko: src/lotnisko.cpp $(COMMON_OBJS) $(HEADERS)
	$(CXX) $(CXXFLAGS) src/lotnisko.cpp $(COMMON_OBJS) -o $@

kontroler: src/kontroler.cpp $(COMMON_OBJS) $(HEADERS)
	$(CXX) $(CXXFLAGS) src/kontroler.cpp $(COMMON_OBJS) -o $@

samolot: src/samolot.cpp $(COMMON_OBJS) $(HEADERS)
	$(CXX) $(CXXFLAGS) src/samolot.cpp $(COMMON_OBJS) -o $@

przyloty: src/przyloty.cpp $(COMMON_OBJS) $(HEADERS)
	$(CXX) $(CXXFLAGS) src/przyloty.cpp $(COMMON_OBJS) -o $@

obsluga_naziemna: src/obsluga_naziemna.cpp $(COMMON_OBJS) $(HEADERS)
	$(CXX) $(CXXFLAGS) src/obsluga_naziemna.cpp $(COMMON_OBJS) -o $@

clean:
	rm -rf $(BUILD_DIR) $(TARGETS) raport_lotnisko.log
