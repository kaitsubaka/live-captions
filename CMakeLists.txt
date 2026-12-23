cmake_minimum_required(VERSION 3.20)
project(live_captions CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/bin)

# Prebuilt SDKs (see scripts/build-deps.cmd). Nothing here is vendored into the repo.
file(TO_CMAKE_PATH "$ENV{USERPROFILE}/tools/sdk" DEFAULT_SDK_DIR)
set(SDK_DIR "${DEFAULT_SDK_DIR}" CACHE PATH "Third-party SDK root")
set(WHISPER_SDK "${SDK_DIR}/whisper.cpp-1.9.6")
set(CT2_SDK     "${SDK_DIR}/ctranslate2-4.9.1")
set(SPM_SDK     "${SDK_DIR}/sentencepiece-0.2.3")

add_executable(live-captions
  src/main.cpp
  src/audio.cpp
  src/asr.cpp
  src/mt.cpp
  src/net.cpp
  src/text.cpp
  src/utf8.manifest  # narrow file APIs in the libraries take UTF-8 (accents in the install path)
)

target_include_directories(live-captions PRIVATE
  src third_party
  ${WHISPER_SDK}/include ${CT2_SDK}/include ${SPM_SDK}/include)

file(GLOB ABSL_LIBS "${SPM_SDK}/lib/absl_*.lib")
target_link_libraries(live-captions PRIVATE
  ${WHISPER_SDK}/lib/whisper.lib ${WHISPER_SDK}/lib/ggml.lib ${WHISPER_SDK}/lib/ggml-base.lib
  ${CT2_SDK}/lib/ctranslate2.lib
  ${SPM_SDK}/lib/sentencepiece.lib ${SPM_SDK}/lib/libprotobuf-lite.lib
  ${SPM_SDK}/lib/libutf8_validity.lib ${SPM_SDK}/lib/libutf8_range.lib ${ABSL_LIBS}
  ws2_32 shell32 dbghelp delayimp)

# The heavy DLLs stay where they are (whisper/CUDA in tools\whisper\bin, CTranslate2 in the SDK).
# They are delay-loaded so main() can point the loader at those folders first.
target_link_options(live-captions PRIVATE
  /DELAYLOAD:whisper.dll /DELAYLOAD:ggml.dll /DELAYLOAD:ggml-base.dll /DELAYLOAD:ctranslate2.dll)

target_compile_definitions(live-captions PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_compile_options(live-captions PRIVATE /W3 /utf-8 /EHsc)

# Test tool: a GPU-bound D3D11 "game" that records frame times (stutter checks, see docs/performance.md).
add_executable(frame-probe tools/frame-probe.cpp)
target_compile_definitions(frame-probe PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_compile_options(frame-probe PRIVATE /W3 /utf-8 /EHsc)

# Unit tests (built into build\ so bin\ stays clean).
add_executable(live-captions-tests tests/tests.cpp src/text.cpp src/net.cpp)
set_target_properties(live-captions-tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
target_include_directories(live-captions-tests PRIVATE src third_party)
target_link_libraries(live-captions-tests PRIVATE ws2_32)
target_compile_definitions(live-captions-tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_compile_options(live-captions-tests PRIVATE /W3 /utf-8 /EHsc)
