import java.io.ByteArrayOutputStream
import org.gradle.api.tasks.Exec

plugins {
  id("com.android.application")
  id("org.jetbrains.kotlin.android")
}

val syncDefaultConfig = tasks.register<Copy>("syncDefaultConfig") {
  from(file("../../gs/bundle/maburgs.default.toml"))
  from(file("../../gs/player/bundle/gs_osd.gfont"))
  into(file("src/main/assets"))
}

val buildQuestUi = tasks.register<Exec>("buildQuestUi") {
  workingDir = file("../../web/ui")
  val npmCmd = if (System.getProperty("os.name").lowercase().contains("win")) "npm.cmd" else "npm"
  commandLine(npmCmd, "run", "build:quest")
  inputs.dir(file("../../web/ui/src"))
  inputs.dir(file("../../web/ui/public"))
  inputs.file(file("../../web/ui/index.html"))
  inputs.file(file("../../web/ui/vite.config.js"))
  outputs.dir(file("src/main/assets/ui"))
}

// The drone release this build pairs with, computed from the mabur pin.
val dronePair: String = run {
  val out = ByteArrayOutputStream()
  val err = ByteArrayOutputStream()
  val rc = project.exec {
    commandLine("python3", "tools/release.py", "drone-pair")
    workingDir = rootDir.parentFile
    standardOutput = out
    errorOutput = err
    isIgnoreExitValue = true
  }.exitValue
  if (rc != 0) throw GradleException(err.toString().trim())
  out.toString().trim()
}

// One commit count per build: monotonic, so a newer snapshot always upgrades an older one.
val commitCount: Int = run {
  val out = ByteArrayOutputStream()
  val rc = project.exec {
    commandLine("git", "rev-list", "--count", "HEAD")
    workingDir = rootDir
    standardOutput = out
    errorOutput = ByteArrayOutputStream()
    isIgnoreExitValue = true
  }.exitValue
  if (rc == 0) out.toString().trim().toInt() else 1
}

val signingEnv = listOf("QUEST_KEYSTORE_FILE", "QUEST_KEYSTORE_PASSWORD", "QUEST_KEY_ALIAS", "QUEST_KEY_PASSWORD")
fun env(name: String): String? = System.getenv(name)?.takeIf { it.isNotEmpty() }

android {
  namespace = "com.mabur.quest"
  compileSdk = 34
  ndkVersion = "27.3.13750724"

  defaultConfig {
    applicationId = "com.mabur.quest"
    minSdk = 29
    targetSdk = 34
    versionCode = commitCount
    versionName = (project.findProperty("questVersion") as String?)?.takeIf { it.isNotEmpty() } ?: "0.1.0"
    buildConfigField("String", "DRONE_PAIR", "\"$dronePair\"")

    ndk {
      abiFilters += "arm64-v8a"
    }

    externalNativeBuild {
      cmake {
        cppFlags += listOf("-std=c++20", "-fexceptions", "-frtti", "-fexperimental-library")
        arguments += listOf("-DANDROID_STL=c++_shared")
        targets += "mabur_quest"
      }
    }
  }

  signingConfigs {
    create("release") {
      env("QUEST_KEYSTORE_FILE")?.let { storeFile = file(it) }
      storePassword = env("QUEST_KEYSTORE_PASSWORD")
      keyAlias = env("QUEST_KEY_ALIAS")
      keyPassword = env("QUEST_KEY_PASSWORD")
    }
  }

  buildTypes {
    release {
      signingConfig = signingConfigs.getByName("release")
      isMinifyEnabled = false
      proguardFiles(
        getDefaultProguardFile("proguard-android-optimize.txt"),
        "proguard-rules.pro"
      )
    }
  }

  compileOptions {
    sourceCompatibility = JavaVersion.VERSION_17
    targetCompatibility = JavaVersion.VERSION_17
  }

  kotlinOptions {
    jvmTarget = "17"
  }

  androidResources {
    noCompress += "gfont"
  }

  buildFeatures {
    prefab = true
    buildConfig = true
  }

  externalNativeBuild {
    cmake {
      path = file("src/main/cpp/CMakeLists.txt")
      version = "3.22.1"
    }
  }
}

tasks.named("preBuild") {
  dependsOn(syncDefaultConfig)
  if (!project.hasProperty("skipUiBuild") || project.property("skipUiBuild") != "true") {
    dependsOn(buildQuestUi)
  }
}

dependencies {
  implementation("org.khronos.openxr:openxr_loader_for_android:1.0.34")
  implementation("androidx.core:core-ktx:1.13.1")
  implementation("androidx.webkit:webkit:1.11.0")
  testImplementation("junit:junit:4.13.2")
}

// Only producing a release APK needs the key; debug builds, sync and the unit tests work without it.
val releaseTasks = setOf("assembleRelease", "bundleRelease", "packageRelease", "validateSigningRelease")
gradle.taskGraph.whenReady {
  if (allTasks.any { it.project == project && it.name in releaseTasks }) {
    val missing = signingEnv.filter { env(it) == null }
    if (missing.isNotEmpty()) {
      throw GradleException("release signing needs ${signingEnv.joinToString(", ")}; missing: ${missing.joinToString(", ")}")
    }
  }
}
