#!/bin/sh
# 构建 neosubs（LSPosed / libxposed API 101 模块）
#
# 依赖（可用环境变量覆盖路径）：
#   ANDROID_ALL_JAR  android.jar 或 Robolectric android-all.jar（编译 / D8 用的 bootclasspath）
#   R8_JAR           含 com.android.tools.r8.D8 的 r8.jar
#   APKSIG_JAR       含 com.android.tools.apksig 的 apksig.jar（可选，仅签名需要）
#   NEOSUBEXT_SO     预编译的原生提取库，默认 prebuilt/libneosubext.so
#   KEYSTORE/KS_PASS 签名用 PKCS12 密钥库路径与口令（不设置则只产出 unsigned.apk）
set -e
cd "$(dirname "$0")"
HERE=$(pwd)
AJ="${ANDROID_ALL_JAR:-$HERE/android-all.jar}"
R8="${R8_JAR:-$HERE/r8.jar}"
APKSIG="${APKSIG_JAR:-$HERE/apksig.jar}"
SO="${NEOSUBEXT_SO:-$HERE/prebuilt/libneosubext.so}"
export SO NEOSUBEXT_SO="$SO"

rm -rf stubapi out dex apk extstub extout extdex
mkdir -p stubapi out dex apk/META-INF/xposed extstub extout extdex

javac -nowarn -source 8 -target 8 -encoding UTF-8 -cp "$AJ" -d stubapi $(find stub-api -name '*.java')
javac -nowarn -source 8 -target 8 -encoding UTF-8 -cp "$AJ:stubapi" -d out $(find src -name '*.java')
java -cp "$R8" com.android.tools.r8.D8 --min-api 24 \
     --lib "$AJ" --lib stubapi \
     --output dex $(find out -name '*.class')

# ---- Ty2Box helper dex（运行时由 InMemoryDexClassLoader 以 app classloader 为父加载）----
javac -nowarn -source 8 -target 8 -encoding UTF-8 -d extstub ext-src/k23.java ext-src/ry2.java ext-src/ty2.java
javac -nowarn -source 8 -target 8 -encoding UTF-8 -cp extstub -d extout ext-src/etaTy2Box.java
java -cp "$R8" com.android.tools.r8.D8 --min-api 24 \
     --lib "$AJ" --lib extstub --output extdex \
     extout/etaTy2Box.class

python3 mkmanifest.py AndroidManifest.xml
python3 mkarsc.py resources.arsc
printf 'minApiVersion=101\ntargetApiVersion=101\n' > apk/META-INF/xposed/module.prop
printf 'live.alist.mpv.gp\n' > apk/META-INF/xposed/scope.list
printf 'com.eta.neosubs.Module\n' > apk/META-INF/xposed/java_init.list

python3 - <<'PY'
import zipfile
z = zipfile.ZipFile('unsigned.apk', 'w')
z.write('AndroidManifest.xml', 'AndroidManifest.xml', zipfile.ZIP_DEFLATED)
z.write('dex/classes.dex', 'classes.dex', zipfile.ZIP_DEFLATED)
z.write('extdex/classes.dex', 'assets/box.dex', zipfile.ZIP_DEFLATED)
z.write('resources.arsc', 'resources.arsc', zipfile.ZIP_STORED)
for n in ['module.prop', 'scope.list', 'java_init.list']:
    z.write('apk/META-INF/xposed/' + n, 'META-INF/xposed/' + n, zipfile.ZIP_DEFLATED)
import os
so = os.environ.get('NEOSUBEXT_SO') or 'prebuilt/libneosubext.so'
z.write(so, 'lib/arm64-v8a/libneosubext.so', zipfile.ZIP_DEFLATED)
z.close()
print('zip ok')
PY

if [ -n "$KEYSTORE" ] && [ -n "$KS_PASS" ]; then
  mkdir -p signout
  javac -cp "$APKSIG" -d signout tools/Sign.java
  java -cp "$APKSIG:signout" Sign "$KEYSTORE" "$KS_PASS" unsigned.apk signed.apk
  echo "signed: $(pwd)/signed.apk"
else
  echo "未设置 KEYSTORE/KS_PASS，跳过签名；产物: $(pwd)/unsigned.apk"
fi
