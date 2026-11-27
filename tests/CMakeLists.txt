add_executable(test_resolver test_resolver.cpp)
target_link_libraries(test_resolver PRIVATE alfs_core)
add_test(NAME DependencyResolverTest COMMAND test_resolver)

add_executable(test_config test_config.cpp)
target_link_libraries(test_config PRIVATE alfs_core)
add_test(NAME ConfigTest COMMAND test_config)
