package com.superclone.client

import android.os.Bundle
import android.util.Log
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import androidx.appcompat.app.AppCompatActivity

class MainActivity : AppCompatActivity(), SurfaceHolder.Callback {

    private lateinit var surfaceView: SurfaceView
    private var videoDecoder: VideoDecoder? = null
    private var networkClient: NetworkClient? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        surfaceView = SurfaceView(this)
        setContentView(surfaceView)
        
        surfaceView.holder.addCallback(this)
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        Log.d("SuperClone", "Surface created")
        
        // Hardcoded server IP for testing (e.g. adb reverse tcp:8080 tcp:8080)
        val serverIp = "127.0.0.1" 
        val serverPort = 8080

        // Initialize decoder matching PC resolution (e.g., 2200x1440 for MatePad 11.5)
        videoDecoder = VideoDecoder(holder.surface, 2200, 1440)
        videoDecoder?.start()

        networkClient = NetworkClient(serverIp, serverPort)
        networkClient?.onFrameReceived = { nalUnit ->
            videoDecoder?.decodeFrame(nalUnit)
        }
        networkClient?.start()
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        Log.d("SuperClone", "Surface changed: $width x $height")
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        Log.d("SuperClone", "Surface destroyed")
        networkClient?.stop()
        videoDecoder?.stop()
    }

    override fun onTouchEvent(event: MotionEvent?): Boolean {
        event?.let {
            // Forward touch/stylus inputs to the PC
            networkClient?.sendInputEvent(it.x, it.y, it.pressure, it.action)
        }
        return super.onTouchEvent(event)
    }
}
