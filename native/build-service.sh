#!/bin/bash
# Build pspkgd.elf (the console-side service payload for the pspkg
# store, PPSA99423) and place it in the native title package so the SDL app can
# start it through elfldr (port 9021).
set -e
export PS5_PAYLOAD_SDK="${PS5_PAYLOAD_SDK:-/opt/ps5-payload-sdk}"
SDK="$PS5_PAYLOAD_SDK"
HB="$SDK/target/user/homebrew"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SVC="$ROOT/service"
BUILD="$ROOT/build/svc"
PKG="$ROOT/package/PPSA99423"
mkdir -p "$BUILD" "$PKG"

# keep sce_sys/param.json contentVersion in sync with package.json version
python3 "$ROOT/tools/sync_param.py"

CFLAGS="-std=c11 -O2 -Wall -Wextra -Wno-unused-function -Wno-unused-variable -Wno-format-truncation -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -I$SVC -I$SVC/vendor/cjson -I$SVC/vendor/sqlite -I$HB/include"

CC="$SDK/bin/prospero-clang"
if [ ! -f "$BUILD/sqlite3.o" ] || [ "$SVC/vendor/sqlite/sqlite3.c" -nt "$BUILD/sqlite3.o" ]; then
    echo "compiling sqlite3..."
    "$CC" -std=c11 -O2 -w -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_OMIT_SHARED_CACHE -DSQLITE_THREADSAFE=1 -DSQLITE_TEMP_STORE=3 -DSQLITE_DEFAULT_MEMSTATUS=0 -I"$SVC/vendor/sqlite" -c "$SVC/vendor/sqlite/sqlite3.c" -o "$BUILD/sqlite3.o"
fi
for f in pspkgd capture cookies rwlock_shim dns_bound dns_wrap; do
    echo "compiling $f.c..."
    "$CC" $CFLAGS -c "$SVC/$f.c" -o "$BUILD/$f.o"
done
"$CC" -c "$SVC/vendor/cjson/cJSON.c" -O2 -w -I"$SVC/vendor/cjson" -o "$BUILD/cJSON.o"

echo "linking pspkgd.elf..."
"$CC" -O2 "$BUILD/pspkgd.o" "$BUILD/capture.o" "$BUILD/cookies.o" "$BUILD/rwlock_shim.o" \
    "$BUILD/dns_bound.o" "$BUILD/dns_wrap.o" "$BUILD/cJSON.o" "$BUILD/sqlite3.o" \
    -o "$BUILD/pspkgd.elf" \
    -Wl,--wrap=getaddrinfo \
    -Wl,--wrap=pthread_rwlock_init -Wl,--wrap=pthread_rwlock_destroy \
    -Wl,--wrap=pthread_rwlock_rdlock -Wl,--wrap=pthread_rwlock_wrlock \
    -Wl,--wrap=pthread_rwlock_tryrdlock -Wl,--wrap=pthread_rwlock_trywrlock \
    -Wl,--wrap=pthread_rwlock_unlock \
    -L"$HB/lib" -lcurl -lpsl -lssl -lcrypto -lzstd -larchive -llzma -lbz2 -lz -lpthread -lm
ls -l "$BUILD/pspkgd.elf"
cp "$BUILD/pspkgd.elf" "$PKG/pspkgd.elf"
echo "built: $PKG/pspkgd.elf"

echo "building updater.elf..."
"$CC" -std=c11 -O2 -Wall -Wextra -Wno-unused-function -o "$BUILD/updater.elf" "$ROOT/updater.c" \
    -lSceUserService -lSceSystemService -lSceSysmodule -lSceNet
ls -l "$BUILD/updater.elf"
cp "$BUILD/updater.elf" "$PKG/updater.elf"
echo "built: $PKG/updater.elf"
