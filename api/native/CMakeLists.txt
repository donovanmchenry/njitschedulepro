cmake_minimum_required(VERSION 3.19)
project(njit_scheduler LANGUAGES CXX)

option(SCHEDULER_BUILD_PYTHON "Build the pybind11 extension" ON)
option(SCHEDULER_SANITIZERS "Enable address and undefined-behavior sanitizers" OFF)
set(SCHEDULER_INSTALL_DIR app CACHE STRING "Python extension install path")

add_library(scheduler STATIC solver.cpp catalog.cpp ingest.cpp)
target_compile_features(scheduler PUBLIC cxx_std_20)
set_target_properties(scheduler PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_EXTENSIONS OFF)

if(SCHEDULER_SANITIZERS)
    target_compile_options(scheduler PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(scheduler PUBLIC -fsanitize=address,undefined)
endif()

if(SCHEDULER_BUILD_PYTHON)
    find_package(Python REQUIRED COMPONENTS Interpreter Development.Module)
    find_package(pybind11 CONFIG QUIET)
    if(NOT pybind11_FOUND)
        execute_process(
            COMMAND "${Python_EXECUTABLE}" -m pybind11 --cmakedir
            OUTPUT_VARIABLE pybind11_DIR
            OUTPUT_STRIP_TRAILING_WHITESPACE
            COMMAND_ERROR_IS_FATAL ANY
        )
        find_package(pybind11 CONFIG REQUIRED)
    endif()
    pybind11_add_module(_native_solver bindings.cpp)
    target_link_libraries(_native_solver PRIVATE scheduler)
    install(TARGETS _native_solver
        LIBRARY DESTINATION "${SCHEDULER_INSTALL_DIR}"
        RUNTIME DESTINATION "${SCHEDULER_INSTALL_DIR}"
    )
endif()

include(CTest)
if(BUILD_TESTING)
    add_executable(scheduler_tests tests.cpp)
    target_link_libraries(scheduler_tests PRIVATE scheduler)
    add_test(NAME scheduler_tests COMMAND scheduler_tests)
endif()

option(SCHEDULER_BUILD_SERVICE "Build the standalone C++ API and scraper" OFF)
if(SCHEDULER_BUILD_SERVICE)
    add_subdirectory(service)
endif()
