@echo off
rem Builds the third-party SDKs into %LIVE_CAPTIONS_TOOLS%\sdk (default %USERPROFILE%\tools\sdk). Run once; delete sdk\src afterwards.
rem Needs: VS 2022 Build Tools, CMake, Ninja, git. The whisper.cpp DLLs must already be in WHISPER_BIN.
setlocal
call "%~dp0vcvars.cmd" || exit /b 1
set "SDK=%LIVE_CAPTIONS_TOOLS%\sdk"
set "WHISPER_BIN=%LIVE_CAPTIONS_TOOLS%\whisper\bin"
set CC=cl
set CXX=cl

rem --- sources (pinned tags)
if not exist "%SDK%\src" mkdir "%SDK%\src"
if not exist "%SDK%\src\whisper.cpp" (
  git clone -q --depth 1 --branch v1.9.6 --filter=blob:none --sparse https://github.com/ggml-org/whisper.cpp "%SDK%\src\whisper.cpp" || exit /b 1
  git -C "%SDK%\src\whisper.cpp" sparse-checkout set include ggml/include || exit /b 1
  if not exist "%SDK%\whisper.cpp-1.9.6\include" mkdir "%SDK%\whisper.cpp-1.9.6\include"
  copy /y "%SDK%\src\whisper.cpp\include\*.h" "%SDK%\whisper.cpp-1.9.6\include\" >nul
  copy /y "%SDK%\src\whisper.cpp\ggml\include\*.h" "%SDK%\whisper.cpp-1.9.6\include\" >nul
)
if not exist "%SDK%\src\ctranslate2" git -c core.longpaths=true clone -q --depth 1 --branch v4.9.1 --recurse-submodules --shallow-submodules https://github.com/OpenNMT/CTranslate2 "%SDK%\src\ctranslate2" || (rmdir /s /q "%SDK%\src\ctranslate2" 2>nul & exit /b 1)
if not exist "%SDK%\src\sentencepiece" git -c core.longpaths=true clone -q --depth 1 --branch v0.2.3 https://github.com/google/sentencepiece "%SDK%\src\sentencepiece" || (rmdir /s /q "%SDK%\src\sentencepiece" 2>nul & exit /b 1)
if not exist "%SDK%\src\onednn" git -c core.longpaths=true clone -q --depth 1 --branch v3.1.1 https://github.com/oneapi-src/oneDNN "%SDK%\src\onednn" || (rmdir /s /q "%SDK%\src\onednn" 2>nul & exit /b 1)
if "%1"=="onednn" goto onednn
if "%1"=="ct2" goto ct2

rem --- import libraries for the prebuilt whisper.cpp 1.9.6 CUDA DLLs
set WLIB=%SDK%\whisper.cpp-1.9.6\lib
if not exist "%WLIB%" mkdir "%WLIB%"
for %%D in (whisper ggml ggml-base) do (
  echo EXPORTS> "%WLIB%\%%D.def"
  for /f "skip=19 tokens=4" %%S in ('dumpbin /nologo /exports "%WHISPER_BIN%\%%D.dll"') do echo %%S>> "%WLIB%\%%D.def"
  lib /nologo /machine:x64 /def:"%WLIB%\%%D.def" /out:"%WLIB%\%%D.lib" || exit /b 1
)

rem --- sentencepiece (static). Visual Studio generator: with Ninja its add_definitions("/Zc:...")
rem leaks into rc.exe for the bundled protobuf and the build fails (RC1212).
if exist "%SDK%\src\sentencepiece\build" rmdir /s /q "%SDK%\src\sentencepiece\build"
cmake -S "%SDK%\src\sentencepiece" -B "%SDK%\src\sentencepiece\build" -G "Visual Studio 17 2022" -A x64 ^
  -DSPM_ENABLE_SHARED=OFF -DCMAKE_INSTALL_PREFIX="%SDK%\sentencepiece-0.2.3" || exit /b 1
cmake --build "%SDK%\src\sentencepiece\build" --config Release --target install -- /m /v:m || exit /b 1
rem sentencepiece's install skips the protobuf-lite it links against; copy it next to the absl libs.
copy /y "%SDK%\src\sentencepiece\build\_deps\protobuf-build\Release\libprotobuf-lite.lib" "%SDK%\sentencepiece-0.2.3\lib\" || exit /b 1
copy /y "%SDK%\src\sentencepiece\build\_deps\protobuf-build\third_party\utf8_range\Release\libutf8_*.lib" "%SDK%\sentencepiece-0.2.3\lib\" || exit /b 1

:onednn
rem --- oneDNN 3.1.1: same version and options CTranslate2 uses for its own Windows wheels,
rem but with MSVC OpenMP instead of Intel's runtime.
cmake -S "%SDK%\src\onednn" -B "%SDK%\src\onednn\build" -G Ninja -DCMAKE_BUILD_TYPE=Release ^
  -DONEDNN_LIBRARY_TYPE=STATIC -DONEDNN_BUILD_EXAMPLES=OFF -DONEDNN_BUILD_TESTS=OFF ^
  -DONEDNN_ENABLE_WORKLOAD=INFERENCE -DONEDNN_ENABLE_PRIMITIVE="CONVOLUTION;REORDER" -DONEDNN_BUILD_GRAPH=OFF ^
  -DONEDNN_CPU_RUNTIME=OMP -DCMAKE_POLICY_VERSION_MINIMUM=3.5 ^
  -DCMAKE_INSTALL_PREFIX="%SDK%\onednn-3.1.1" || exit /b 1
cmake --build "%SDK%\src\onednn\build" --target install || exit /b 1

:ct2
rem --- CTranslate2 (CPU: oneDNN GEMM incl. int8 VNNI + MSVC OpenMP, runtime ISA dispatch)
if exist "%SDK%\src\ctranslate2\build" rmdir /s /q "%SDK%\src\ctranslate2\build"
cmake -S "%SDK%\src\ctranslate2" -B "%SDK%\src\ctranslate2\build" -G Ninja -DCMAKE_BUILD_TYPE=Release ^
  -DWITH_MKL=OFF -DWITH_DNNL=ON -DWITH_RUY=OFF -DOPENMP_RUNTIME=COMP -DBUILD_CLI=OFF -DBUILD_TESTS=OFF ^
  -DCMAKE_PREFIX_PATH="%SDK%\onednn-3.1.1" -DCMAKE_POLICY_VERSION_MINIMUM=3.5 ^
  -DCMAKE_INSTALL_PREFIX="%SDK%\ctranslate2-4.9.1" || exit /b 1
cmake --build "%SDK%\src\ctranslate2\build" --target install || exit /b 1
echo deps OK
