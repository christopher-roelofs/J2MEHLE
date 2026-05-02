// Plugin versions declared once for the whole composite (this app + the
// launcher KMP library at ../../launcher). The launcher's build.gradle.kts
// re-applies these plugins without versions when included via settings.
plugins {
    id("com.android.application")             version "8.5.2"  apply false
    id("com.android.library")                 version "8.5.2"  apply false
    id("org.jetbrains.kotlin.android")        version "2.0.21" apply false
    kotlin("multiplatform")                   version "2.0.21" apply false
    id("org.jetbrains.compose")               version "1.7.1"  apply false
    id("org.jetbrains.kotlin.plugin.compose") version "2.0.21" apply false
}
