// A bare application that shows one page with the engine, for trying the engine out. Not a browser.
plugins {
    id("com.android.application")
}

android {
    namespace = "sk.mostka.lienka.enginetest"
    // The NDK strips the debug information from the engine's libraries as they go into the APK.
    ndkVersion = "29.0.13599879"
    compileSdk {
        version = release(37) { minorApiLevel = 2 }
    }

    defaultConfig {
        applicationId = "sk.mostka.lienka.enginetest"
        minSdk = 35
        targetSdk = 37
        versionCode = 1
        versionName = "0.1.0"
        ndk {
            abiFilters += "arm64-v8a"
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    lint {
        disable += "ChromeOsAbiSupport"
    }
}

dependencies {
    implementation(project(":ladybird"))
}
