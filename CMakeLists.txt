cmake_minimum_required(VERSION 3.16)
project(mini_redis CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif()
if(NOT MSVC)
  add_compile_options(-Wall -Wextra -Wno-unused-parameter)
endif()

# 核心库：除 main.cpp 以外的全部源文件（每一步新增模块自动加入）
file(GLOB CORE_SRCS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/*.cpp)
list(REMOVE_ITEM CORE_SRCS ${CMAKE_SOURCE_DIR}/src/main.cpp)
add_library(mredis_core STATIC ${CORE_SRCS})
target_include_directories(mredis_core PUBLIC ${CMAKE_SOURCE_DIR}/src)
if(WIN32)
  target_link_libraries(mredis_core PUBLIC ws2_32)
endif()

add_executable(mini-redis-server src/main.cpp)
target_link_libraries(mini-redis-server PRIVATE mredis_core)

# 单元测试：所有 tests/test_*.cpp 链接成一个可执行文件
enable_testing()
file(GLOB TEST_SRCS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/*.cpp)
add_executable(unit_tests ${TEST_SRCS})
target_link_libraries(unit_tests PRIVATE mredis_core)
add_test(NAME unit_tests COMMAND unit_tests)
