package com.superclone.client.transport

import java.io.IOException
import java.net.Socket

/** A way to reach the PC server. connect() either returns a connected socket or throws. */
interface Transport {
    val name: String

    @Throws(IOException::class)
    fun connect(): Socket
}
