package com.filispeen.Wellcam.transport

import android.content.Context
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo

private const val WellcamServiceType = "_wellcam._tcp."
private const val WellcamServiceName = "Wellcam"

class NsdAdvertiser(context: Context) {
    private val nsd = context.applicationContext.getSystemService(Context.NSD_SERVICE) as? NsdManager
    private val lock = Any()
    private var listener: NsdManager.RegistrationListener? = null

    fun start(port: Int) {
        val manager = nsd ?: return
        synchronized(lock) {
            if (listener != null) return
            val regListener = object : NsdManager.RegistrationListener {
                override fun onServiceRegistered(serviceInfo: NsdServiceInfo) = Unit
                override fun onRegistrationFailed(serviceInfo: NsdServiceInfo, errorCode: Int) {
                    synchronized(lock) {
                        if (listener === this) listener = null
                    }
                }
                override fun onServiceUnregistered(serviceInfo: NsdServiceInfo) = Unit
                override fun onUnregistrationFailed(serviceInfo: NsdServiceInfo, errorCode: Int) = Unit
            }
            val info = NsdServiceInfo().apply {
                serviceName = WellcamServiceName
                serviceType = WellcamServiceType
                setPort(port)
            }
            listener = regListener
            runCatching {
                manager.registerService(info, NsdManager.PROTOCOL_DNS_SD, regListener)
            }.onFailure {
                listener = null
            }
        }
    }

    fun stop() {
        val manager = nsd ?: return
        val current = synchronized(lock) {
            val l = listener
            listener = null
            l
        } ?: return
        runCatching { manager.unregisterService(current) }
    }
}
