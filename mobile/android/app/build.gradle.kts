import java.net.URI
import java.security.MessageDigest
import javax.inject.Inject

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
    id("org.jetbrains.kotlin.plugin.compose")
}

android {
    namespace = "com.archstreamer.client"
    compileSdk = 36

    defaultConfig {
        applicationId = "com.archstreamer.client"
        minSdk = 26
        targetSdk = 36
        versionCode = 1
        versionName = "0.1.0"

        externalNativeBuild {
            cmake {
                cppFlags += listOf("-std=c++20")
            }
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
        }
    }

    signingConfigs {
        create("release") {
            val storePath = providers.gradleProperty("archstreamer.android.keystore")
                .orElse(providers.environmentVariable("ARCHSTREAMER_ANDROID_KEYSTORE"))
                .orNull
                ?: "${System.getProperty("user.home")}/.android/debug.keystore"
            storeFile = file(storePath)
            storePassword = providers.gradleProperty("archstreamer.android.storePassword")
                .orElse(providers.environmentVariable("ARCHSTREAMER_ANDROID_STORE_PASSWORD"))
                .orNull
                ?: "android"
            keyAlias = providers.gradleProperty("archstreamer.android.keyAlias")
                .orElse(providers.environmentVariable("ARCHSTREAMER_ANDROID_KEY_ALIAS"))
                .orNull
                ?: "androiddebugkey"
            keyPassword = providers.gradleProperty("archstreamer.android.keyPassword")
                .orElse(providers.environmentVariable("ARCHSTREAMER_ANDROID_KEY_PASSWORD"))
                .orNull
                ?: storePassword
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            signingConfig = signingConfigs.getByName("release")
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro",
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

    buildFeatures {
        compose = true
        // Needed for TEMP frame-pace debug (BuildConfig.DEBUG). Remove with pace code.
        buildConfig = true
    }

    packaging {
        jniLibs {
            // wstunnel is a program, so it has to be a file on disk to be run.
            useLegacyPackaging = true
            keepDebugSymbols += "**/libwstunnel.so"
        }
        resources {
            excludes += "/META-INF/{AL2.0,LGPL2.1}"
        }
    }
}

/** Downloads the official wstunnel build that VPN over TCP runs, and checks it. */
abstract class FetchWstunnel @Inject constructor(
    private val archives: ArchiveOperations,
    private val files: FileSystemOperations,
) : DefaultTask() {
    @get:Input abstract val version: Property<String>
    @get:Input abstract val sha256: Property<String>
    @get:OutputDirectory abstract val jniLibs: DirectoryProperty
    @get:OutputDirectory abstract val assets: DirectoryProperty

    @TaskAction
    fun fetch() {
        val name = "wstunnel_${version.get()}_android_arm64.tar.gz"
        val url = "https://github.com/erebe/wstunnel/releases/download/v${version.get()}/$name"
        val bytes = URI(url).toURL().openStream().use { it.readBytes() }
        val actual = MessageDigest.getInstance("SHA-256").digest(bytes)
            .joinToString("") { "%02x".format(it) }
        check(actual == sha256.get()) { "$name has checksum $actual, expected ${sha256.get()}" }
        val archive = temporaryDir.resolve(name).apply { writeBytes(bytes) }
        files.sync {
            from(archives.tarTree(archives.gzip(archive))) { include("wstunnel") }
            eachFile { path = "arm64-v8a/libwstunnel.so" }
            includeEmptyDirs = false
            into(jniLibs)
        }
        files.sync {
            from(archives.tarTree(archives.gzip(archive))) { include("LICENSE") }
            eachFile { path = "licenses/wstunnel.txt" }
            includeEmptyDirs = false
            into(assets)
        }
    }
}

val fetchWstunnel = tasks.register<FetchWstunnel>("fetchWstunnel") {
    version = "11.1.0"
    sha256 = "6f00cc63740f1602168e5d6a5b0bc5dab6bbe77ef613e2b11fe68f881641ce7f"
}

androidComponents {
    onVariants { variant ->
        variant.sources.jniLibs?.addGeneratedSourceDirectory(fetchWstunnel, FetchWstunnel::jniLibs)
        variant.sources.assets?.addGeneratedSourceDirectory(fetchWstunnel, FetchWstunnel::assets)
    }
}

dependencies {
    val composeBom = platform("androidx.compose:compose-bom:2024.10.01")
    implementation(composeBom)
    implementation("androidx.compose.ui:ui")
    implementation("androidx.compose.ui:ui-tooling-preview")
    implementation("androidx.compose.material3:material3")
    implementation("androidx.compose.material:material-icons-extended")
    implementation("androidx.activity:activity-compose:1.9.3")
    implementation("androidx.core:core-ktx:1.15.0")
    implementation("androidx.lifecycle:lifecycle-runtime-ktx:2.8.7")
    implementation("androidx.lifecycle:lifecycle-viewmodel-compose:2.8.7")
    implementation("org.jetbrains.kotlinx:kotlinx-coroutines-android:1.9.0")
    // sshj needs a full BouncyCastle; Android's bundled "BC" stub lacks X25519.
    implementation("com.hierynomus:sshj:0.38.0")
    implementation("org.bouncycastle:bcprov-jdk18on:1.78.1")
    implementation("org.bouncycastle:bcpkix-jdk18on:1.78.1")
    implementation("com.google.zxing:core:3.5.3")
    implementation("com.journeyapps:zxing-android-embedded:4.3.0")

    testImplementation("junit:junit:4.13.2")

    debugImplementation("androidx.compose.ui:ui-tooling")
}
