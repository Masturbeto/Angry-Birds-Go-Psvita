#!/bin/bash
# Compila el loader abgo-vita con VitaSDK softfp (necesario para las .so de Android).
# Uso:  ./build.sh            -> build/eboot.bin
set -e
cd "$(dirname "$0")"

export VITASDK="${VITASDK_SOFTFP:-C:/vitasdk-softfp}"
export PATH="$(cygpath -u "$VITASDK")/bin:$PATH"

CC=arm-vita-eabi-gcc
OUT=build
mkdir -p "$OUT/obj"

CFLAGS="-O2 -g -Wall -Wno-unused -fno-optimize-sibling-calls -mcpu=cortex-a9 -mfpu=neon -mthumb \
 -Isrc -Ilib/so_util -Ilib/FalsoJNI -DFALSOJNI_DEBUGLEVEL=3"

SRCS="src/main.c src/util.c src/android.c src/pthr.c src/java.c src/glwrap.c src/installer.c \
 lib/so_util/so_util.c \
 lib/FalsoJNI/FalsoJNI.c lib/FalsoJNI/FalsoJNI_ImplBridge.c lib/FalsoJNI/FalsoJNI_Logger.c lib/FalsoJNI/converter.c"

OBJS=""
for s in $SRCS; do
	o="$OUT/obj/$(basename "${s%.c}").o"
	echo "CC $s"
	$CC $CFLAGS -c "$s" -o "$o"
	OBJS="$OBJS $o"
done
# dynlib.c redeclara funciones de libc como void(void): sin builtins ni avisos
echo "CC src/dynlib.c"
$CC $CFLAGS -fno-builtin -w -c src/dynlib.c -o "$OUT/obj/dynlib.o"
OBJS="$OBJS $OUT/obj/dynlib.o"

LIBS="-lvitaGL -lvitashark -lSceShaccCgExt -lmathneon -lOpenSLES -lsndfile -lvorbisenc -lvorbis -logg -lFLAC -lopus -lmp3lame -lmpg123 \
 -ltaihen_stub -lkubridge_stub -lSceShaccCg_stub -lSceKernelDmacMgr_stub -lSceGxm_stub -lSceDisplay_stub -lSceCtrl_stub \
 -lSceTouch_stub -lScePower_stub -lSceAppUtil_stub -lSceAppMgr_stub -lSceAudio_stub -lSceAudioIn_stub -lSceCommonDialog_stub \
 -lSceSysmodule_stub -lSceIme_stub -lSceMotion_stub -lSceRazorCapture_stub_weak -lSceLibKernel_stub -lSceVshBridge_stub \
 -lz -lm -lpthread -lc"

echo "LD eboot.velf"
# vita-elf-create appends its import/export tables (~4 KB) right after the
# code segment. If that segment ends less than that before the next 64 KB
# boundary (where the data segment starts) the tool overruns its buffer and
# crashes. Detect it and relink with a padding object that moves the end.
rm -f "$OUT/abgo.velf" "$OUT/eboot.bin"
WRAP=""
link() { arm-vita-eabi-g++ -Wl,-q $WRAP -o "$OUT/abgo.elf" $OBJS $1 -Llib/opensles/libopensles $LIBS -lstdc++ || exit 1; }
link ""
read VADDR MEMSZ < <(arm-vita-eabi-readelf -lW "$OUT/abgo.elf" | awk '$1=="LOAD"{print $3, $6; exit}')
END=$(( VADDR + MEMSZ ))
ROOM=$(( (0x10000 - (END & 0xFFFF)) & 0xFFFF ))
if [ $ROOM -lt 8192 ]; then
	PAD=$(( ROOM + 8192 ))
	echo "segmento de codigo termina a $ROOM bytes de 64 KB: relleno de $PAD bytes"
	echo "__attribute__((used, aligned(4))) const unsigned char abgo_link_pad[$PAD] = {1};" > "$OUT/obj/pad.c"
	$CC -c "$OUT/obj/pad.c" -o "$OUT/obj/pad.o"
	link "$OUT/obj/pad.o"
fi
vita-elf-create "$OUT/abgo.elf" "$OUT/abgo.velf" >/dev/null 2>&1 || { echo "ERROR: vita-elf-create fallo"; exit 1; }
vita-make-fself -c "$OUT/abgo.velf" "$OUT/eboot.bin" || exit 1
echo "OK -> $OUT/eboot.bin"
