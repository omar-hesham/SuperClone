plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "com.superclone.client"
    compileSdk = 35

    defaultConfig {
        applicationId = "com.superclone.client"
        minSdk = 26
        targetSdk = 34
        versionCode = 1
        versionName = "1.0"
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt"), "proguard-rules.pro")
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_1_8
        targetCompatibility = JavaVersion.VERSION_1_8
    }
    kotlinOptions {
        jvmTarget = "1.8"
    }
    buildFeatures {
        viewBinding = true
    }
}

dependencies {
    implementation("androidx.core:core-ktx:1.12.0")
    implementation("androidx.appcompat:appcompat:1.6.1")
    implementation("com.google.android.material:material:1.11.0")
    implementation("androidx.constraintlayout:constraintlayout:2.1.4")
    // Front-buffered rendering for the local ink overlay: writes the stroke
    // into the buffer the display is scanning out from, skipping the
    // Choreographer wait and the triple-buffer queue a normal View pays.
    implementation("androidx.graphics:graphics-core:1.0.3")

    // JVM unit tests. The state model and the transition table are written
    // without Android imports precisely so they can run here, with no device
    // and no emulator.
    testImplementation("junit:junit:4.13.2")
}
