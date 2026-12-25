$files = Get-ChildItem lib/nofrendo -Recurse -Filter *.c | ForEach-Object FullName
& "$HOME/.platformio/packages/toolchain-gccmingw32/bin/gcc.exe" -w -O1 -Ilib/nofrendo tests/smoke.c src/core.c $files -o .deps/test.exe
if ($LASTEXITCODE -eq 0) { & .deps/test.exe }
