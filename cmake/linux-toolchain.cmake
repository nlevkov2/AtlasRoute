# Select the provisioned compiler explicitly; configure does not acquire tools.
set(CMAKE_CXX_COMPILER /opt/atlas/llvm/bin/clang++)
set(CMAKE_MAKE_PROGRAM /opt/atlas/ninja/ninja CACHE FILEPATH "Pinned Ninja")
set(Python3_EXECUTABLE /opt/atlas/python/bin/python3.12 CACHE FILEPATH "Pinned Python")
