include(CMakeFindDependencyMacro)
find_dependency(OOATransport CONFIG)
include("${CMAKE_CURRENT_LIST_DIR}/OOACoreAudioTargets.cmake")
