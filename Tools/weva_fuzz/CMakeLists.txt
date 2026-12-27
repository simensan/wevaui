add_executable(weva_fuzz main.cpp)
target_link_libraries(weva_fuzz PRIVATE weva)
add_test(NAME weva_fuzz COMMAND weva_fuzz 1 --pages=150 ${CMAKE_CURRENT_SOURCE_DIR}/../oracle/corpus/samples)
