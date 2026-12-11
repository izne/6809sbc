# Distributed under the OSI-approved BSD 3-Clause License.  See accompanying
# file Copyright.txt or https://cmake.org/licensing for details.

cmake_minimum_required(VERSION ${CMAKE_VERSION}) # this file comes with cmake

# If CMAKE_DISABLE_SOURCE_CHANGES is set to true and the source directory is an
# existing directory in our source tree, calling file(MAKE_DIRECTORY) on it
# would cause a fatal error, even though it would be a no-op.
if(NOT EXISTS "/home/izne/6809sbc/build/_deps/mc6809-src")
  file(MAKE_DIRECTORY "/home/izne/6809sbc/build/_deps/mc6809-src")
endif()
file(MAKE_DIRECTORY
  "/home/izne/6809sbc/build/_deps/mc6809-build"
  "/home/izne/6809sbc/build/_deps/mc6809-subbuild/mc6809-populate-prefix"
  "/home/izne/6809sbc/build/_deps/mc6809-subbuild/mc6809-populate-prefix/tmp"
  "/home/izne/6809sbc/build/_deps/mc6809-subbuild/mc6809-populate-prefix/src/mc6809-populate-stamp"
  "/home/izne/6809sbc/build/_deps/mc6809-subbuild/mc6809-populate-prefix/src"
  "/home/izne/6809sbc/build/_deps/mc6809-subbuild/mc6809-populate-prefix/src/mc6809-populate-stamp"
)

set(configSubDirs )
foreach(subDir IN LISTS configSubDirs)
    file(MAKE_DIRECTORY "/home/izne/6809sbc/build/_deps/mc6809-subbuild/mc6809-populate-prefix/src/mc6809-populate-stamp/${subDir}")
endforeach()
if(cfgdir)
  file(MAKE_DIRECTORY "/home/izne/6809sbc/build/_deps/mc6809-subbuild/mc6809-populate-prefix/src/mc6809-populate-stamp${cfgdir}") # cfgdir has leading slash
endif()
