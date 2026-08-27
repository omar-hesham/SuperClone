package com.superclone.client.transport

import java.net.InetSocketAddress
import java.net.Socket

/** Wi-Fi fallback: direct LAN connection to the PC's Wi-Fi listener. */
class WifiTransport(private val host: String, private val port: Int = 8081) : Transport {
    override val name = "Wi-Fi ($host)"
    override val isUsb = false

    override fun connect(): Socket {
        val socket = Socket()
        socket.connect(InetSocketAddress(host, port), 3000)
        return socket
    }
}
