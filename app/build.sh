#!/bin/bash
# build.sh: Mi9 FPV viewer APK without gradle (aapt2 + javac + d8 + zipalign + apksigner from the Android SDK).
# ANDROID_SDK (default ~/android-sdk) needs build-tools 35.0.1 and platforms/android-35 (override BUILD_TOOLS).
# Signs with a self-made debug key in ~/.mi9fpv.keystore. Output: ../rx/out/mi9fpv.apk
set -e
cd "$(dirname "$0")"
SDK=${ANDROID_SDK:-$HOME/android-sdk}; BT=$SDK/build-tools/${BUILD_TOOLS:-35.0.1}; JAR=$SDK/platforms/android-35/android.jar
rm -rf build; mkdir -p build/classes build/dex
$BT/aapt2 link -o build/base.apk --manifest AndroidManifest.xml -I $JAR --min-sdk-version 29 --target-sdk-version 35
javac -source 11 -target 11 -classpath $JAR -d build/classes $(find src -name '*.java') 2>&1 | grep -v "warning: \[options\]" || true
$BT/d8 --min-api 29 --lib $JAR --output build/dex $(find build/classes -name '*.class')
mkdir -p ../rx/out
cp build/base.apk build/unsigned.apk
python3 -c "import zipfile,sys; z=zipfile.ZipFile(\"build/unsigned.apk\",\"a\"); z.write(\"build/dex/classes.dex\",\"classes.dex\"); z.close()"
$BT/zipalign -f 4 build/unsigned.apk build/aligned.apk
KS=$HOME/.mi9fpv.keystore
[ -f $KS ] || keytool -genkeypair -keystore $KS -storepass android -keypass android -alias fpv -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=mi9fpv" >/dev/null 2>&1
$BT/apksigner sign --ks $KS --ks-pass pass:android --key-pass pass:android --out ../rx/out/mi9fpv.apk build/aligned.apk
ls -la ../rx/out/mi9fpv.apk
