pluginManagement {
  repositories {
    google()
    // Maven Central was returning HTTP 429 for the Android build's plugin
    // transitive dependencies. Use Google's Maven Central mirror first.
    maven { url = uri("https://maven-central.storage-download.googleapis.com/maven2/") }
    mavenCentral()
    gradlePluginPortal()
  }
}
dependencyResolutionManagement {
  repositoriesMode.set(RepositoriesMode.FAIL_ON_PROJECT_REPOS)
  repositories {
    google()
    // Keep the same mirror first for app/runtime dependencies.
    maven { url = uri("https://maven-central.storage-download.googleapis.com/maven2/") }
    mavenCentral()
  }
}
rootProject.name = "hakuX"
include(":app")
