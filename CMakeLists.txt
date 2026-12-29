cmake_minimum_required(VERSION 3.20)
project(linebounce VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# The runtime static library MUST NEVER be built with -fsanitize=thread.
add_library(linebounce STATIC
    src/model.cpp
    src/runtime.cpp
    src/tsan_shim.cpp
)
target_include_directories(linebounce
    PUBLIC  "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_compile_options(linebounce PRIVATE -O2 -Wall -Wextra -fno-exceptions -fno-rtti)
target_link_libraries(linebounce PUBLIC pthread)
# Wrap pthread_mutex_lock and reject pthread_cond_wait / timedwait in user binaries.
target_link_options(linebounce INTERFACE
    -Wl,--wrap=pthread_mutex_lock
    -Wl,--wrap=pthread_cond_wait
    -Wl,--wrap=pthread_cond_timedwait
)

set(LB_USER_OPT "-O1" CACHE STRING "Optimization flag for instrumented user code (-O1 or -O2)")
set(LB_USER_FLAGS
    "${LB_USER_OPT}" -g -fsanitize=thread
    -mllvm -tsan-instrument-read-before-write=true
    -Wall -Wextra
)

function(lb_add_instrumented_target name)
    add_executable(${name} ${ARGN})
    target_compile_options(${name} PRIVATE ${LB_USER_FLAGS})
    target_link_libraries(${name} PRIVATE linebounce)
endfunction()

enable_testing()

# 1. Demos
lb_add_instrumented_target(demo demos/demo_main.cpp)

# 2. Symbol coverage torture check (fails if any __tsan_* symbol is unresolved)
add_executable(torture_symbols tests/torture_symbols.cpp)
target_compile_options(torture_symbols PRIVATE ${LB_USER_FLAGS})
target_link_libraries(torture_symbols PRIVATE linebounce)

find_program(NM_BIN nm)
if(NM_BIN)
    add_test(
        NAME symbol_coverage
        COMMAND sh -c "! ${NM_BIN} -u $<TARGET_FILE:torture_symbols> | grep '__tsan_'"
    )
endif()

# 3. Differential model test (uninstrumented: tests fast vs naive byte reference model on 100k traces)
add_executable(test_models tests/test_models.cpp src/model.cpp)
target_include_directories(test_models PRIVATE include src)
target_compile_options(test_models PRIVATE -O2 -Wall -Wextra)
add_test(NAME model_differential COMMAND test_models)

# 4. Atomic correctness test (instrumented vs uninstrumented reference)
lb_add_instrumented_target(test_atomics tests/test_atomics.cpp)
add_test(NAME atomic_correctness COMMAND test_atomics)

# 5. Adversarial fixtures (true/false sharing, straddle, 64 vs 128B, mutex, 8 threads, spin loop, identity replay)
lb_add_instrumented_target(test_adversarial tests/test_adversarial.cpp)
add_test(NAME adversarial_fixtures COMMAND test_adversarial)

# 6. Counterfactual replay == real edit across 200 seeds
lb_add_instrumented_target(test_replay tests/test_replay.cpp)
add_test(NAME replay_equals_edit COMMAND test_replay)

# 7. Determinism across 100 separate process launches
lb_add_instrumented_target(test_determinism_worker tests/test_determinism.cpp)
add_test(
    NAME determinism_100_launches
    COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_determinism.sh" $<TARGET_FILE:test_determinism_worker>
)

# 8. Demo smoke tests
add_test(NAME demo_counters COMMAND demo counters)
add_test(NAME demo_spsc COMMAND demo spsc)
