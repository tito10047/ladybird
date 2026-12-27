// The Ladybird engine as an Android library: LadybirdEngine and LadybirdTab, the services that run the helper processes,
// and the native libraries and resources that the CMake build stages (UI/cmake/AndroidExtras.cmake).
plugins {
    id("com.android.library")
}

// Where the CMake build put android/{jniLibs,assets}, relative to the root of the Gradle build that uses this module.
val nativeDirectory = providers.gradleProperty("ladybird.nativeDir").orNull
    ?: throw GradleException("Set the Gradle property ladybird.nativeDir to the android/ directory of the engine's CMake build")

android {
    namespace = "sk.mostka.lienka.ladybird"
    // The NDK strips the debug information from the native libraries as they go into the AAR or APK.
    ndkVersion = "29.0.13599879"
    compileSdk {
        version = release(37) { minorApiLevel = 2 }
    }

    defaultConfig {
        minSdk = 35
        consumerProguardFiles("consumer-rules.pro")
        ndk {
            abiFilters += "arm64-v8a"
        }
    }

    sourceSets {
        getByName("main") {
            jniLibs.directories.add(rootProject.file("$nativeDirectory/jniLibs").path)
            assets.directories.add(rootProject.file("$nativeDirectory/assets").path)
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
}
