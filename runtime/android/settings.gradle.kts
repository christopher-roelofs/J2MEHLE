pluginManagement {
    repositories {
        google()
        mavenCentral()
        gradlePluginPortal()
    }
}

dependencyResolutionManagement {
    repositoriesMode.set(RepositoriesMode.FAIL_ON_PROJECT_REPOS)
    repositories {
        google()
        mavenCentral()
        // Compose Multiplatform artefacts the launcher pulls in.
        maven("https://maven.pkg.jetbrains.space/public/p/compose/dev")
    }
}

rootProject.name = "j2me-android"
include(":app")

// Pull the launcher (Kotlin Multiplatform Compose module) into this build as
// a sibling project. Its android target builds an AAR consumed by :app. The
// launcher's own standalone settings.gradle.kts is ignored when included
// here — settings are per-build, not per-project.
include(":launcher")
project(":launcher").projectDir = file("../../launcher")
