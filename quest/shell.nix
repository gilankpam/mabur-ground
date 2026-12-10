# Build and install the Quest app from one shell (NixOS or nix on any distro):
#   nix-shell quest/shell.nix --run 'npm ci --prefix web/ui && cd quest && gradle assembleDebug'   # build
#   nix-shell quest/shell.nix --run 'npm ci --prefix web/ui && cd quest && gradle installDebug'    # build + adb install on the attached headset (developer mode + USB debugging on)
# Versions follow .github/workflows/quest.yml. Gradle is nixpkgs gradle_8 (CI pins 8.7; nixpkgs has no 8.7).
{ pkgs ? import <nixpkgs> {
    config.allowUnfree = true;
    config.android_sdk.accept_license = true;
  } }:
let
  sdk = pkgs.androidenv.composeAndroidPackages {
    platformVersions = [ "34" ];
    buildToolsVersions = [ "34.0.0" ];
    includeNDK = true;
    ndkVersions = [ "27.3.13750724" ];
    cmakeVersions = [ "3.22.1" ];
    includeEmulator = false;
    includeSystemImages = false;
  };
in
pkgs.mkShell {
  packages = [ sdk.androidsdk sdk.platform-tools pkgs.jdk17 pkgs.gradle_8 pkgs.nodejs_22 pkgs.python3 pkgs.git ];
  shellHook = ''
    export ANDROID_HOME=${sdk.androidsdk}/libexec/android-sdk
    export ANDROID_SDK_ROOT=$ANDROID_HOME
    export ANDROID_NDK_ROOT=$ANDROID_HOME/ndk/27.3.13750724
    export JAVA_HOME=${pkgs.jdk17}
    # AGP's downloaded aapt2 is a dynamic binary NixOS cannot run
    export GRADLE_OPTS="-Dorg.gradle.project.android.aapt2FromMavenOverride=$ANDROID_HOME/build-tools/34.0.0/aapt2"
  '';
}
