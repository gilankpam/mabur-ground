FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive
ENV ANDROID_HOME=/opt/android-sdk
ENV ANDROID_SDK_ROOT=/opt/android-sdk
ENV JAVA_HOME=/usr/lib/jvm/java-17-openjdk-amd64
ENV GRADLE_HOME=/opt/gradle/gradle-8.7
ENV PATH="${GRADLE_HOME}/bin:${ANDROID_HOME}/cmdline-tools/latest/bin:${ANDROID_HOME}/platform-tools:${PATH}"

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    curl \
    git \
    ninja-build \
    openjdk-17-jdk-headless \
    python3 \
    unzip \
    xz-utils \
  && rm -rf /var/lib/apt/lists/*

# Node.js 22 LTS
ARG NODE_VER=v22.14.0
RUN curl -fsSL "https://nodejs.org/dist/${NODE_VER}/node-${NODE_VER}-linux-x64.tar.xz" -o /tmp/node.tar.xz \
  && tar -xJf /tmp/node.tar.xz -C /usr/local --strip-components=1 \
  && rm -f /tmp/node.tar.xz

# Gradle 8.7
RUN mkdir -p /opt/gradle \
  && curl -fsSL "https://services.gradle.org/distributions/gradle-8.7-bin.zip" -o /tmp/gradle.zip \
  && unzip -q /tmp/gradle.zip -d /opt/gradle \
  && rm -f /tmp/gradle.zip

# Android SDK cmdline-tools + platforms/build-tools/NDK/CMake
RUN mkdir -p "${ANDROID_HOME}/cmdline-tools" \
  && curl -fsSL "https://dl.google.com/android/repository/commandlinetools-linux-11076708_latest.zip" -o /tmp/cmdline.zip \
  && unzip -q /tmp/cmdline.zip -d /tmp/cmdline \
  && mv /tmp/cmdline/cmdline-tools "${ANDROID_HOME}/cmdline-tools/latest" \
  && rm -rf /tmp/cmdline.zip /tmp/cmdline \
  && yes | sdkmanager --licenses >/dev/null || true \
  && sdkmanager \
       "platform-tools" \
       "platforms;android-34" \
       "build-tools;34.0.0" \
       "ndk;27.3.13750724" \
       "cmake;3.22.1"

WORKDIR /work/mabur-ground/quest
