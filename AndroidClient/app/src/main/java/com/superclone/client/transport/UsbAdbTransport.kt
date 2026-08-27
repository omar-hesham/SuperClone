package com.superclone.client.transport

import java.net.InetSocketAddress
import java.net.Socket

/**
 * USB mode: the PC installs `adb reverse tcp:8080 tcp:<hostPort>`, so this
 * device's own loopback port 8080 tunnels over the cable to the PC listener.
 * Short timeout - if the tunnel is absent the connect must fail fast so the
 * manager can try Wi-Fi.
 */
class UsbAdbTransport(private val port: Int = 8080) : Transport {
    override val name = "USB"
    override val isUsb = true

    override fun connect(): Socket {
        val socket = Socket()
        socket.connect(InetSocketAddress("127.0.0.1", port), 700)
        return socket
    }
}
