package com.superclone.client.connection

enum class ConnectionState {
    IDLE,
    CONNECTING,
    STREAMING,
    DISCONNECTED,
    BACKOFF,
}
