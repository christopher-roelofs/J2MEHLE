import org.jetbrains.compose.desktop.application.dsl.TargetFormat
import org.jetbrains.kotlin.gradle.ExperimentalWasmDsl
import org.jetbrains.kotlin.gradle.dsl.JvmTarget

// Plugin versions resolve from the consuming build's plugins block. When
// this module participates in runtime/android's composite build the versions
// come from runtime/android/build.gradle.kts; when it builds standalone the
// versions come from launcher/settings.gradle.kts plugin management.
plugins {
    kotlin("multiplatform")
    // Library, not application. The Android-flavoured launcher ships as part
    // of the runtime APK (runtime/android consumes this module). Standalone
    // "launcher only on Android" makes no sense — without the native runtime
    // there's nothing to launch.
    id("com.android.library")
    id("org.jetbrains.compose")
    id("org.jetbrains.kotlin.plugin.compose")
}

group = "org.j2me.launcher"
version = "0.1.0"

// Repositories live in the consuming build's settings.gradle.kts (this module
// is consumed by both runtime/android's build and its own standalone build;
// both supply mavenCentral / google / compose-dev so we don't duplicate).

kotlin {
    jvmToolchain(17)

    // -- Desktop (JVM) --
    jvm("desktop") {
        compilerOptions {
            jvmTarget.set(JvmTarget.JVM_17)
        }
    }

    // -- Android --
    androidTarget {
        compilerOptions {
            jvmTarget.set(JvmTarget.JVM_17)
        }
    }

    // -- iOS (device + simulator) --
    iosX64()
    iosArm64()
    iosSimulatorArm64()

    // -- Web (wasm) --
    @OptIn(ExperimentalWasmDsl::class)
    wasmJs {
        browser {
            commonWebpackConfig {
                outputFileName = "launcher.js"
            }
        }
        binaries.executable()
    }

    // Intermediate source set: code shared by desktop + android (both JVM)
    // but not iOS / wasm. Holds the JAR scanner, JSON config IO, and other
    // java.* code that wouldn't compile on Native or wasm.
    applyDefaultHierarchyTemplate()

    sourceSets {
        val commonMain by getting {
            dependencies {
                implementation(compose.runtime)
                implementation(compose.foundation)
                implementation(compose.material3)
                implementation(compose.materialIconsExtended)
                implementation(compose.ui)
                implementation(compose.components.resources)
                implementation("org.jetbrains.kotlinx:kotlinx-coroutines-core:1.9.0")
            }
        }

        // jvmMain is the umbrella for desktopMain + androidMain shared code.
        val jvmMain by creating {
            dependsOn(commonMain)
        }

        val desktopMain by getting {
            dependsOn(jvmMain)
            dependencies {
                implementation(compose.desktop.currentOs)
                implementation("org.jetbrains.kotlinx:kotlinx-coroutines-swing:1.9.0")
            }
        }

        val androidMain by getting {
            dependsOn(jvmMain)
            dependencies {
                implementation("androidx.activity:activity-compose:1.9.3")
                implementation("androidx.core:core-ktx:1.13.1")
                implementation("androidx.documentfile:documentfile:1.0.1")
                implementation("org.jetbrains.kotlinx:kotlinx-coroutines-android:1.9.0")
            }
        }

        val iosMain by getting

        val wasmJsMain by getting
    }
}

android {
    namespace = "org.j2me.launcher"
    compileSdk = 35

    defaultConfig {
        minSdk = 24
    }

    sourceSets["main"].apply {
        manifest.srcFile("src/androidMain/AndroidManifest.xml")
        res.srcDirs("src/androidMain/res")
    }

    buildTypes {
        release {
            isMinifyEnabled = false
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
}

compose.desktop {
    application {
        mainClass = "org.j2me.launcher.MainKt"
        nativeDistributions {
            targetFormats(TargetFormat.AppImage, TargetFormat.Deb)
            packageName = "j2me-launcher"
            packageVersion = "0.1.0"
        }
    }
}
