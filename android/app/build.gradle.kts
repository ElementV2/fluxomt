import java.util.Properties

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

// Clé de publication, gardée hors du dépôt : %USERPROFILE%\.fluxomt\android-keystore.properties
// (storeFile, storePassword, keyAlias, keyPassword), ou le fichier désigné par FLUXOMT_KEYSTORE_PROPERTIES.
val keystoreProps = file(System.getenv("FLUXOMT_KEYSTORE_PROPERTIES")
    ?: "${System.getProperty("user.home")}/.fluxomt/android-keystore.properties")

android {
    namespace = "fr.fluxomt.android"
    compileSdk = 35
    ndkVersion = "28.2.13676358"

    defaultConfig {
        applicationId = "fr.fluxomt.android"
        minSdk = 26
        targetSdk = 35
        versionCode = 1
        // Le numéro de version n'existe qu'ici (versionCode : +1 à chaque version publiée).
        versionName = "1.0.0"
        ndk {
            // libvmx n'a de chemin optimisé que pour ARM 64 bits (NEON) et x86-64 : téléphones et tablettes arm64
            abiFilters += listOf("arm64-v8a")
        }
        externalNativeBuild {
            cmake {
                arguments += listOf("-DANDROID_STL=c++_static")
            }
        }
    }

    signingConfigs {
        if (keystoreProps.exists()) {
            create("release") {
                val p = Properties().apply { keystoreProps.inputStream().use { load(it) } }
                storeFile = file(p.getProperty("storeFile"))
                storePassword = p.getProperty("storePassword")
                keyAlias = p.getProperty("keyAlias")
                keyPassword = p.getProperty("keyPassword")
            }
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            // Sans la clé de publication, la version « release » est signée avec la clé de débogage pour
            // rester installable (mais ne peut pas mettre à jour une version publiée).
            signingConfig = signingConfigs.findByName("release") ?: signingConfigs.getByName("debug")
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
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
        buildConfig = true
    }
}

base {
    archivesName.set("FluxOMT-Android-${android.defaultConfig.versionName}")
}
