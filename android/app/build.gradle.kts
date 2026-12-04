plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

val sherpaVersion = "1.13.8"
val sherpaAbis = listOf("arm64-v8a", "armeabi-v7a")
val sherpaArchive = layout.buildDirectory.file("sherpa/sherpa-onnx-v$sherpaVersion-android.tar.bz2")
val sherpaJniLibs = layout.buildDirectory.dir("sherpa/jniLibs")

val spotifyClientId: String = providers.environmentVariable("SPOTIFY_CLIENT_ID").orNull
    ?.takeIf { it.isNotBlank() }
    ?: providers.gradleProperty("spotifyClientId").getOrElse("")

android {
    namespace = "com.theblitzteam.blitzdj"
    compileSdk = 35

    defaultConfig {
        applicationId = "com.theblitzteam.blitzdj"
        minSdk = 24
        targetSdk = 35
        versionCode = 4
        versionName = "0.4.0"

        buildConfigField("String", "SPOTIFY_CLIENT_ID", "\"$spotifyClientId\"")

        ndk {
            abiFilters += listOf("arm64-v8a", "armeabi-v7a")
        }

        externalNativeBuild {
            cmake {
                arguments += listOf(
                    "-DANDROID_STL=c++_static",
                    "-DBLITZDJ_ENABLE_BLUETOOTH=OFF",
                    "-DBLITZDJ_BUILD_CLI=OFF",
                    "-DBLITZDJ_INSTALL_ASSETS=OFF"
                )
            }
        }
    }

    externalNativeBuild {
        cmake {
            path = file("../../CMakeLists.txt")
        }
    }

    buildFeatures {
        buildConfig = true
    }

    buildTypes {
        release {
            isMinifyEnabled = true
            isShrinkResources = true
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro"
            )
            signingConfig = signingConfigs.getByName("debug")
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }

    lint {
        abortOnError = false
        checkReleaseBuilds = false
    }

    packaging {
        jniLibs {
            useLegacyPackaging = false
        }
    }

    sourceSets {
        getByName("main") {
            jniLibs.srcDir(sherpaJniLibs)
        }
    }
}

val downloadSherpa by tasks.registering {
    val archive = sherpaArchive.get().asFile
    outputs.file(archive)

    doLast {
        if (!archive.exists() || archive.length() == 0L) {
            archive.parentFile.mkdirs()
            val partial = File(archive.parentFile, archive.name + ".part")
            val url = uri("https://github.com/k2-fsa/sherpa-onnx/releases/download/v$sherpaVersion/sherpa-onnx-v$sherpaVersion-android.tar.bz2").toURL()

            url.openStream().use { input ->
                partial.outputStream().use { output -> input.copyTo(output) }
            }

            partial.renameTo(archive)
        }
    }
}

val extractSherpa by tasks.registering(Copy::class) {
    dependsOn(downloadSherpa)

    from(tarTree(resources.bzip2(sherpaArchive.get().asFile))) {
        sherpaAbis.forEach { abi ->
            include("**/jniLibs/$abi/libsherpa-onnx-c-api.so")
            include("**/jniLibs/$abi/libonnxruntime.so")
        }

        eachFile {
            path = path.substringAfter("jniLibs/")
        }

        includeEmptyDirs = false
    }

    into(sherpaJniLibs)
}

tasks.named("preBuild") {
    dependsOn(extractSherpa)
}

dependencies {
    implementation("androidx.core:core-ktx:1.13.1")
    implementation("androidx.appcompat:appcompat:1.7.0")
    implementation("androidx.recyclerview:recyclerview:1.3.2")
    implementation("androidx.palette:palette-ktx:1.0.0")
    implementation("com.google.android.material:material:1.12.0")
    implementation("io.coil-kt:coil:2.7.0")
}
