#!/bin/sh
# Paquete portable para Linux y macOS (x86-64). En Windows: scripts/dist.sh.
#
# Copia el binario ya compilado, las bibliotecas que no trae el sistema (libc++, GLFW) en
# lib/ -- el ejecutable las busca ahi por su rpath relativo --, el lanzador y las licencias.
# Vulkan NO se incluye: el cargador tiene que ser el del sistema para ver sus drivers.
#
# Uso:  sh scripts/dist_unix.sh <dir-de-build> [dir-de-salida]
set -e
cd "$(dirname "$0")/.."
BUILD="${1:?uso: dist_unix.sh <dir-de-build> [salida]}"
VER=$(sed -n 's/.*kVersion = "\([^"]*\)".*/\1/p' src/core/system.hpp | head -1)
[ -n "$VER" ] || VER=dev
case "$(uname -s)" in Darwin) SYS=macos ;; *) SYS=linux ;; esac
NAME="kestrel64-$VER-$SYS-x86_64"
OUT="${2:-dist-$SYS}"
EXE="$BUILD/kestrel64"
[ -x "$EXE" ] || { echo "no hay $EXE -- compila primero"; exit 1; }

rm -rf "$OUT"
D="$OUT/$NAME"
mkdir -p "$D/lib" "$D/tools"
cp "$EXE" "$D/kestrel64"
cp LICENSE "$D/LICENSE.txt"
cp THIRD-PARTY.txt "$D/"
cp -r tools/launcher "$D/tools/"
rm -rf "$D/tools/launcher/__pycache__" "$D/tools/launcher/cache"
rm -f "$D"/tools/launcher/*.cfg
if grep -q '^KESTREL_GPU:BOOL=ON' "$BUILD/CMakeCache.txt"; then echo gpu; else echo soft; fi > "$D/kestrel64.build"

if [ "$SYS" = linux ]; then
  ldd "$EXE" | awk '/=> \// {print $1, $3}' | while read -r n p; do
    case "$n" in
      libc++*|libunwind*|libglfw*) cp -L "$p" "$D/lib/$n"; echo "  + $n" ;;
    esac
  done
else
  otool -L "$EXE" | awk 'NR>1 {print $1}' | grep -v '^/usr/lib\|^/System\|^@' | while read -r p; do
    n=$(basename "$p")
    cp -L "$p" "$D/lib/$n"; chmod u+w "$D/lib/$n"
    install_name_tool -change "$p" "@executable_path/lib/$n" "$D/kestrel64"
    install_name_tool -id "@executable_path/lib/$n" "$D/lib/$n"
    codesign --force --sign - "$D/lib/$n"
    echo "  + $n"
  done
  codesign --force --sign - "$D/kestrel64"
fi

cat > "$D/LEEME.txt" <<'TXT'
kestrel64 -- emulador de Nintendo 64

  ./kestrel64                 abre la biblioteca (desde una terminal: ./kestrel64 --library)
  ./kestrel64 juego.z64 --play
  python3 tools/launcher/kestrel_launcher.py     lanzador web completo

El menu aparece al mover el raton. El perfil se guarda en ~/.kestrel64-profile.json.
Vulkan se usa si el sistema lo tiene (en macOS: MoltenVK); si no, SoftRDP y OpenGL.
macOS: el binario es x86-64; en Apple Silicon necesita Rosetta 2. No esta notarizado: la
primera vez, clic derecho > Abrir.
No incluye ninguna ROM.
TXT
{
  echo "kestrel64 $VER"
  echo "sistema: $SYS x86_64"
  echo "commit:  $(git rev-parse --short HEAD 2>/dev/null || echo '?')$(git diff --quiet 2>/dev/null || echo ' (arbol sucio)')"
  echo "backend: $(cat "$D/kestrel64.build")"
} > "$D/VERSION.txt"
tar -czf "$NAME.tar.gz" -C "$OUT" "$NAME"
echo "paquete: $NAME.tar.gz"
