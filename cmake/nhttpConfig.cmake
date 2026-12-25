include(CMakeFindDependencyMacro)
find_dependency(CURL 7.85)
include(${CMAKE_CURRENT_LIST_DIR}/nhttpTargets.cmake)
