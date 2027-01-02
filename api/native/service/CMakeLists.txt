include(FetchContent)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()
find_package(CURL REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(ZLIB REQUIRED)
find_package(ICU REQUIRED COMPONENTS uc)
find_package(LibXml2 REQUIRED)
find_package(Threads REQUIRED)

FetchContent_Declare(njit_httplib
    URL https://codeload.github.com/yhirose/cpp-httplib/tar.gz/refs/tags/v0.28.0
    URL_HASH SHA256=ccb32f9832c906d571f61794f453223dbb724ba738265551e3cd28ca325b529d)
FetchContent_Declare(njit_json
    URL https://codeload.github.com/nlohmann/json/tar.gz/refs/tags/v3.12.0
    URL_HASH SHA256=4b92eb0c06d10683f7447ce9406cb97cd4b453be18d7279320f7b2f025c10187)
FetchContent_Declare(njit_hiredis
    URL https://codeload.github.com/redis/hiredis/tar.gz/refs/tags/v1.3.0
    URL_HASH SHA256=25cee4500f359cf5cad3b51ed62059aadfc0939b05150c1f19c7e2829123631c)
set(HTTPLIB_USE_ZLIB_IF_AVAILABLE ON CACHE BOOL "")
set(HTTPLIB_USE_OPENSSL_IF_AVAILABLE OFF CACHE BOOL "")
set(JSON_BuildTests OFF CACHE BOOL "")
set(ENABLE_SSL ON CACHE BOOL "")
set(DISABLE_TESTS ON CACHE BOOL "")
set(BUILD_SHARED_LIBS OFF CACHE BOOL "")
FetchContent_MakeAvailable(njit_httplib njit_json njit_hiredis)

add_library(njit_service_support STATIC common.cpp catalog_data.cpp exports.cpp limits.cpp integrations.cpp)
target_compile_features(njit_service_support PUBLIC cxx_std_20)
target_include_directories(njit_service_support PUBLIC .. PRIVATE "${njit_hiredis_SOURCE_DIR}")
target_link_libraries(njit_service_support PUBLIC scheduler nlohmann_json::nlohmann_json
    PRIVATE CURL::libcurl ZLIB::ZLIB OpenSSL::Crypto ICU::uc hiredis hiredis_ssl)

add_executable(njit_schedule_api server.cpp)
target_link_libraries(njit_schedule_api PRIVATE njit_service_support httplib::httplib Threads::Threads)
if(APPLE)
    find_library(COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)
    find_library(CFNETWORK_FRAMEWORK CFNetwork REQUIRED)
    target_link_libraries(njit_schedule_api PRIVATE "${COREFOUNDATION_FRAMEWORK}" "${CFNETWORK_FRAMEWORK}")
endif()
add_executable(njit_catalog_scraper scrape.cpp)
target_link_libraries(njit_catalog_scraper PRIVATE njit_service_support ZLIB::ZLIB LibXml2::LibXml2)
install(TARGETS njit_schedule_api njit_catalog_scraper RUNTIME DESTINATION bin)

if(BUILD_TESTING)
    add_executable(njit_service_tests tests.cpp)
    target_link_libraries(njit_service_tests PRIVATE njit_service_support)
    add_test(NAME njit_service_tests COMMAND njit_service_tests)
endif()
