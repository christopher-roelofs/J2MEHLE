rootProject.name = "j2me-launcher"

pluginManagement {
    repositories {
        gradlePluginPortal()
        mavenCentral()
        google()
    }
    // Plugin versions used here when launcher builds standalone (its main
    // build.gradle.kts intentionally omits versions so it can also be
    // consumed from runtime/android's composite build).
    plugins {
        kotlin("multiplatform")                   version "2.0.21"
        id("com.android.application")             version "8.5.2"
        id("com.android.library")                 version "8.5.2"
        id("org.jetbrains.compose")               version "1.7.1"
        id("org.jetbrains.kotlin.plugin.compose") version "2.0.21"
    }
}

dependencyResolutionManagement {
    repositories {
        mavenCentral()
        google()
        maven("https://maven.pkg.jetbrains.space/public/p/compose/dev")
    }
}
