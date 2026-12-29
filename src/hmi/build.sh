#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# build.sh -- build the "Carplay Settings" HMI Java agent + attach client.
#
# Requires: JDK 8+ (javac/jar) and the target unit's HMI main JAR via HMI_JAR.
# Outputs into src/hmi/build/ (copy to bin/ and update pins when releasing).
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
SRC="$HERE/src"
OUT="$HERE/build"
HMI_JAR="${HMI_JAR:-$HERE/../../../MIB3_RE/data/carstatus_work/MIBHMI-STD-H40.272.304-bin.jar}"
CPS_STAMP="${CPS_STAMP:-$(date -u +%Y%m%d%H%M)}"
CPS_PKG="hmilive.cps${CPS_STAMP}"

die() { echo "src/hmi/build.sh: $*" >&2; exit 1; }
[ -f "$HMI_JAR" ] || die "HMI jar not found: $HMI_JAR (set HMI_JAR=/path/to/MIBHMI-STD-*.jar)"

if [ -n "${JAVA_HOME:-}" ] && [ -x "$JAVA_HOME/bin/javac" ]; then
    JAVAC="$JAVA_HOME/bin/javac"; JAR="$JAVA_HOME/bin/jar"
else
    JAVAC=$(command -v javac || true); JAR=$(command -v jar || true)
fi
[ -n "$JAVAC" ] && [ -n "$JAR" ] || die "javac/jar not found (set JAVA_HOME)"

if "$JAVAC" --help 2>&1 | grep -q -- '--release'; then
    R8="--release 8"
else
    R8="-source 8 -target 8"
fi

rm -rf "$OUT/classes-attach" "$OUT/classes-cps" "$OUT/staged-cps" "$OUT/manifests"
rm -f "$OUT/attach-client.jar" "$OUT"/cps-agent-*.jar
mkdir -p "$OUT/classes-attach" "$OUT/classes-cps" "$OUT/staged-cps/$CPS_PKG" "$OUT/manifests"

echo "== building Carplay Settings HMI menu (package $CPS_PKG) =="

for f in UiAgent.java UiLog.java UiImpl.java; do
    sed -e "s/^package hmilive\.cps;/package $CPS_PKG;/" \
        -e "s/\bhmilive\.cps\./$CPS_PKG./g" \
        "$SRC/hmilive/cps/$f" > "$OUT/staged-cps/$CPS_PKG/$f"
done

"$JAVAC" $R8 -Xlint:-options -cp "$SRC:$HMI_JAR:$OUT/staged-cps" -d "$OUT/classes-cps" \
    "$OUT/staged-cps/$CPS_PKG/UiLog.java" \
    "$OUT/staged-cps/$CPS_PKG/UiImpl.java" \
    "$OUT/staged-cps/$CPS_PKG/UiAgent.java"

TOOLS_JAR="$(dirname "$(dirname "$JAVAC")")/lib/tools.jar"
if [ -f "$TOOLS_JAR" ]; then
    "$JAVAC" -Xlint:-options -source 8 -target 8 -cp "$TOOLS_JAR" -d "$OUT/classes-attach" \
        "$SRC/hmilive/SafeLog.java" "$SRC/hmilive/AttachClient.java"
else
    "$JAVAC" -Xlint:-options -source 8 -target 8 -d "$OUT/classes-attach" \
        "$SRC/hmilive/SafeLog.java" "$SRC/hmilive/AttachClient.java"
fi

printf 'Manifest-Version: 1.0\nAgent-Class: %s.UiAgent\nCan-Redefine-Classes: false\nCan-Retransform-Classes: false\n\n' \
    "$CPS_PKG" > "$OUT/manifests/cps.mf"
printf 'Manifest-Version: 1.0\n\n' > "$OUT/manifests/client.mf"

"$JAR" cfm "$OUT/cps-agent-$CPS_STAMP.jar" "$OUT/manifests/cps.mf" -C "$OUT/classes-cps" .
"$JAR" cfm "$OUT/attach-client.jar" "$OUT/manifests/client.mf" -C "$OUT/classes-attach" .

# Verify Java 8 classfile major version (52) for the unit's Azul 1.8.0_242 JVM
for c in "$OUT"/classes-cps/hmilive/cps"$CPS_STAMP"/*.class; do
    [ "$(od -An -t u1 -j 7 -N 1 "$c" | tr -d ' ')" = "52" ] || die "$c is not Java 8 bytecode"
done

echo "built:"
ls -lh "$OUT/attach-client.jar" "$OUT/cps-agent-$CPS_STAMP.jar"
