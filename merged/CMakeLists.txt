cmake_minimum_required(VERSION 3.20)
project(GCTUFoodDelivery CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# On Windows with vcpkg, run cmake with:
#   -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake
# so find_package() below can locate the vcpkg-installed libraries.

find_package(Threads REQUIRED)
find_package(CURL REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(Boost REQUIRED)   # Crow needs Boost.Asio for networking

add_executable(gctu_server
    src/app.cpp
)

target_include_directories(gctu_server PRIVATE
    third_party        # crow_all.h lives here
    src
)

target_link_libraries(gctu_server PRIVATE
    Threads::Threads
    CURL::libcurl
    OpenSSL::Crypto
    Boost::boost
)
