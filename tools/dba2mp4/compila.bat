@echo off
rem Compila dba2mp4.exe con MinGW-w64 (g++ nel PATH) oppure MSVC (Developer Command Prompt)
where g++ >nul 2>nul && (g++ -O3 -std=c++17 -municode -static -s -o dba2mp4.exe dba2mp4.cpp & goto fine)
where cl >nul 2>nul && (cl /nologo /O2 /std:c++17 /EHsc /DUNICODE /D_UNICODE dba2mp4.cpp /Fe:dba2mp4.exe & goto fine)
echo Nessun compilatore trovato (g++ o cl).
:fine
pause
