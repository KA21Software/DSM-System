# Compila la biblioteca estática libdsm.a, las pruebas y las aplicaciones.
# -pthread habilita los hilos POSIX; -MMD -MP genera dependencias de los encabezados.
CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -g -Wall -Wextra -pthread
CPPFLAGS += -Iinclude -MMD -MP
LDLIBS   += -pthread

BUILD := build
LIB   := $(BUILD)/libdsm.a

SRCS      := $(wildcard src/*.cpp)
OBJS      := $(SRCS:src/%.cpp=$(BUILD)/src/%.o)
TEST_SRCS := $(wildcard tests/test_*.cpp)
TESTS     := $(TEST_SRCS:tests/%.cpp=$(BUILD)/tests/%)
APP_SRCS  := $(wildcard apps/*.cpp)
APPS      := $(APP_SRCS:apps/%.cpp=$(BUILD)/apps/%)

# Sin fuentes en src/ todavia no hay biblioteca que enlazar.
ifneq ($(OBJS),)
LIB_DEP := $(LIB)
endif

.PHONY: all test itest clean demo
all: $(LIB_DEP) $(TESTS) $(APPS)

# Biblioteca estática: se copia dentro de cada ejecutable que la enlaza.
$(LIB): $(OBJS)
	ar rcs $@ $^

$(BUILD)/src/%.o: src/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

$(BUILD)/tests/%: tests/%.cpp $(LIB_DEP)
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< $(LIB_DEP) $(LDLIBS) -o $@

$(BUILD)/apps/%: apps/%.cpp $(LIB_DEP)
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $< $(LIB_DEP) $(LDLIBS) -o $@

# make test: pruebas unitarias.
test: $(TESTS)
	@for t in $(TESTS); do echo "== $$t"; $$t || exit 1; done

# make itest: pruebas de integración, varios procesos de esta PC haciendo de nodos (minutos).
itest: all
	tests/test_cluster.sh 3
	tests/test_cluster.sh 4
	tests/test_apps.sh 3 256 6
	tests/test_failure.sh

clean:
	rm -rf $(BUILD)

-include $(OBJS:.o=.d)

demo: all
	tests/demo_local.sh
