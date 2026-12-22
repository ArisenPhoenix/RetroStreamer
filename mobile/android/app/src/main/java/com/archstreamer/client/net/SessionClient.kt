package com.archstreamer.client.net

import com.archstreamer.client.media.MediaUris
import com.archstreamer.client.media.RtpOpusPlayer
import com.archstreamer.client.media.RtpVideoPlayer
import com.archstreamer.client.protocol.ControllerInfo
import com.archstreamer.client.protocol.ClientDeviceCapabilities
import com.archstreamer.client.protocol.ClientDeviceClass
import com.archstreamer.client.protocol.ControllerState
import com.archstreamer.client.protocol.DiscControlAction
import com.archstreamer.client.protocol.DisplayLayoutPreference
import com.archstreamer.client.protocol.EmulatorControlAction
import com.archstreamer.client.protocol.EmulatorControlState
import com.archstreamer.client.protocol.GameInfo
import com.archstreamer.client.protocol.GameSessionMode
import com.archstreamer.client.protocol.HostWelcome
import com.archstreamer.client.protocol.IncomingPacket
import com.archstreamer.client.protocol.LinkAction
import com.archstreamer.client.protocol.MediaEndpoint
import com.archstreamer.client.protocol.MediaQualityTier
import com.archstreamer.client.protocol.MediaStreamBitrate
import com.archstreamer.client.protocol.MediaStreamFeel
import com.archstreamer.client.protocol.MediaStreamSize
import com.archstreamer.client.protocol.PacketCodec
import com.archstreamer.client.protocol.Protocol
import com.archstreamer.client.protocol.SeatAssignment
import com.archstreamer.client.protocol.SessionReady
import com.archstreamer.client.protocol.SessionStarting
import com.archstreamer.client.protocol.SoftKeyboardRequest
import com.archstreamer.client.protocol.SoftKeyboardResponse
import android.graphics.ImageFormat
import android.media.ImageReader
import android.os.Handler
import android.os.HandlerThread
import android.view.Surface
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.util.concurrent.atomic.AtomicReference

private const val DEFAULT_MIN_GAP_PACKETS_FOR_SOFT_FLUSH = 16
// Chromecast/Amlogic keeps decoding through small RTP gaps, but MediaCodec.flush()
// regularly paints stale rows as top-of-screen bars. For TV, prefer depayloader
// drop-until-IDR recovery and reserve codec flush for actual decode stalls.
private const val TV_MIN_GAP_PACKETS_FOR_SOFT_FLUSH = Int.MAX_VALUE
private const val DEFAULT_SOFT_FLUSH_MIN_INTERVAL_NS = 5_000_000_000L
private const val TV_SOFT_FLUSH_MIN_INTERVAL_NS = DEFAULT_SOFT_FLUSH_MIN_INTERVAL_NS
private const val DEFAULT_REORDER_BUFFER_PACKETS = 16
private const val TV_REORDER_BUFFER_PACKETS = 32

private data class VideoRecoveryPolicy(
    val minGapPacketsForSoftFlush: Int,
    val softFlushMinIntervalNs: Long,
    val reorderBufferPackets: Int,
)

private fun videoRecoveryPolicyFor(deviceClass: ClientDeviceClass): VideoRecoveryPolicy =
    if (deviceClass == ClientDeviceClass.Tv) {
        VideoRecoveryPolicy(
            minGapPacketsForSoftFlush = TV_MIN_GAP_PACKETS_FOR_SOFT_FLUSH,
            softFlushMinIntervalNs = TV_SOFT_FLUSH_MIN_INTERVAL_NS,
            reorderBufferPackets = TV_REORDER_BUFFER_PACKETS,
        )
    } else {
        VideoRecoveryPolicy(
            minGapPacketsForSoftFlush = DEFAULT_MIN_GAP_PACKETS_FOR_SOFT_FLUSH,
            softFlushMinIntervalNs = DEFAULT_SOFT_FLUSH_MIN_INTERVAL_NS,
            reorderBufferPackets = DEFAULT_REORDER_BUFFER_PACKETS,
        )
    }

private fun rtpVideoPlayerFor(
    port: Int,
    deviceClass: ClientDeviceClass,
    holdAfterFirstAccessUnit: Boolean = false,
): RtpVideoPlayer {
    val policy = videoRecoveryPolicyFor(deviceClass)
    return RtpVideoPlayer(
        listenPort = port,
        holdAfterFirstAccessUnit = holdAfterFirstAccessUnit,
        minGapPacketsForSoftFlush = policy.minGapPacketsForSoftFlush,
        softFlushMinIntervalNs = policy.softFlushMinIntervalNs,
        reorderBufferPackets = policy.reorderBufferPackets,
    )
}

data class CatalogResult(
    val host: String,
    val controlPort: Int,
    /** Games to show in the UI (may have per-user blocks applied). */
    val games: List<GameInfo>,
    val catalogRevision: Long,
    /**
     * Unfiltered offerings snapshot for the next GameListRequest cache hit.
     * Must not include per-user blocks or a later unchanged reply will stay incomplete.
     */
    val cacheGames: List<GameInfo> = games,
    val blocksRevision: Long = 0L,
    val blockedGameIds: List<String> = emptyList(),
)

/**
 * Matches ClientSessionService::begin — open TCP, ask for GameList, return catalog.
 * [fetch] closes afterward; [fetchAndHoldPresence] keeps the TCP for Users-tab Connected.
 */
object CatalogFetcher {
    fun fetch(
        host: String,
        controlPort: Int = Protocol.DEFAULT_CONTROL_PORT,
        knownRevision: Long = 0L,
        knownGames: List<GameInfo> = emptyList(),
    ): CatalogResult {
        ControlConnection(host, controlPort).use { conn ->
            conn.connect()
            return fetchOn(conn, host, controlPort, knownRevision, knownGames)
        }
    }

    /**
     * Fetch catalog then announce LobbyPresence on the same socket.
     * Caller owns the returned connection until play starts or disconnect.
     */
    fun fetchAndHoldPresence(
        host: String,
        controlPort: Int,
        username: String,
        password: String,
        knownRevision: Long = 0L,
        knownGames: List<GameInfo> = emptyList(),
        knownBlocksRevision: Long = 0L,
        knownBlockedIds: List<String> = emptyList(),
    ): Pair<CatalogResult, ControlConnection> {
        val conn = ControlConnection(host, controlPort)
        try {
            conn.connect()
            val catalog = fetchOn(conn, host, controlPort, knownRevision, knownGames)
            conn.send(
                PacketCodec.lobbyPresence(
                    username,
                    password,
                    clientBlocksRevision = knownBlocksRevision,
                ),
            )
            var blocksRevision = knownBlocksRevision
            var blockedIds = knownBlockedIds
            var legacyFiltered: List<GameInfo>? = null
            while (true) {
                when (val ack = conn.receive()) {
                    is IncomingPacket.CatalogBlocks -> {
                        blocksRevision = ack.blocksRevision
                        if (ack.full) {
                            blockedIds = ack.blockedGameIds
                        }
                    }
                    is IncomingPacket.Catalog -> {
                        // Legacy host resent a user-filtered catalog after auth.
                        legacyFiltered = ack.value.games.sortedWith(
                            compareBy(
                                { it.systemName.lowercase() },
                                { it.title().lowercase() },
                                { it.version.lowercase() },
                            ),
                        )
                    }
                    is IncomingPacket.LobbyPresenceAck -> break
                    is IncomingPacket.Error -> error(ack.value.message)
                    else -> error("expected LobbyPresenceAck, got $ack")
                }
            }
            val blocked = blockedIds.toSet()
            val filteredGames = legacyFiltered
                ?: catalog.games.filterNot { it.id in blocked }
            return CatalogResult(
                host = host,
                controlPort = controlPort,
                games = filteredGames,
                catalogRevision = catalog.catalogRevision,
                cacheGames = catalog.cacheGames,
                blocksRevision = blocksRevision,
                blockedGameIds = blockedIds,
            ) to conn
        } catch (t: Throwable) {
            runCatching { conn.close() }
            throw t
        }
    }

    private fun fetchOn(
        conn: ControlConnection,
        host: String,
        controlPort: Int,
        knownRevision: Long,
        knownGames: List<GameInfo>,
    ): CatalogResult {
        fun request(revision: Long): IncomingPacket {
            conn.send(PacketCodec.gameListRequest(revision))
            return conn.receive()
        }

        fun fromPacket(packet: IncomingPacket.Catalog, fallbackGames: List<GameInfo>): CatalogResult {
            if (!packet.value.full && packet.value.games.isEmpty()) {
                return CatalogResult(
                    host = host,
                    controlPort = controlPort,
                    games = fallbackGames,
                    catalogRevision = packet.value.catalogRevision,
                    cacheGames = fallbackGames,
                )
            }
            val games = packet.value.games.sortedWith(
                compareBy(
                    { it.systemName.lowercase() },
                    { it.title().lowercase() },
                    { it.version.lowercase() },
                ),
            )
            return CatalogResult(
                host = host,
                controlPort = controlPort,
                games = games,
                catalogRevision = packet.value.catalogRevision,
                cacheGames = games,
            )
        }

        when (val packet = request(knownRevision)) {
            is IncomingPacket.Catalog -> {
                // Unchanged reply with no local cache → ask for a full replace.
                if (!packet.value.full &&
                    packet.value.games.isEmpty() &&
                    knownGames.isEmpty()
                ) {
                    when (val full = request(0L)) {
                        is IncomingPacket.Catalog -> return fromPacket(full, emptyList())
                        is IncomingPacket.Error -> error(full.value.message)
                        else -> error("expected GameList, got $full")
                    }
                }
                return fromPacket(packet, knownGames)
            }
            is IncomingPacket.Error -> error(packet.value.message)
            else -> error("expected GameList, got $packet")
        }
    }
}

data class JoinedPlaySession(
    val host: String,
    val controlPort: Int,
    val inputPort: Int,
    val welcome: HostWelcome,
    val seats: SeatAssignment,
    val ready: SessionReady,
    val starting: SessionStarting?,
    val media: MediaEndpoint?,
    val device: ClientDeviceCapabilities,
    @Volatile var videoPlayer: RtpVideoPlayer?,
    @Volatile var audioPlayer: RtpOpusPlayer?,
    private val control: ControlConnection,
    private val inputSocket: DatagramSocket,
    private val inputAddress: InetAddress,
) : AutoCloseable {
    private var inputSequence: Long = 0
    private var keyboardSequence: Long = 0
    private var heartbeatSequence: Long = 0
    private val pendingSoftKeyboard = AtomicReference<SoftKeyboardRequest?>(null)

    @Volatile
    private var stagingPlayer: RtpVideoPlayer? = null

    @Volatile
    private var stagingUri: String? = null

    @Volatile
    private var stagingReadySent = false

    @Volatile
    private var stagingLastWaitLogMs = 0L

    /** Headless decode probe so cutover ACK waits for real frames, not just RTP AUs. */
    private var stagingProbeReader: ImageReader? = null
    private var stagingProbeThread: HandlerThread? = null
    private var promotedProbeReader: ImageReader? = null
    private var promotedProbeThread: HandlerThread? = null

    private fun videoPlayerForPort(port: Int): RtpVideoPlayer =
        rtpVideoPlayerFor(port, device.deviceClass)

    @Volatile
    var wantedTier: Int = MediaQualityTier.Medium.id

    @Volatile
    var wantedSize: Int = MediaStreamSize.P540.id

    @Volatile
    var wantedFeel: Int = MediaStreamFeel.LowLatency.id

    @Volatile
    var wantedBitrate: Int = MediaStreamBitrate.Kbps3500.id

    @Volatile
    var displayLayout: Int = DisplayLayoutPreference.Landscape.id

    fun sendController(localPlayer: Int, state: ControllerState) {
        sendControllerCopies(localPlayer, state, copies = 1)
    }

    /**
     * UDP pad sample(s). On edges, [copies] > 1 with distinct timestamps so the host
     * still sees the press if one datagram is lost (mirrors desktop kChangeCopies).
     */
    fun sendControllerCopies(localPlayer: Int, state: ControllerState, copies: Int) {
        val n = copies.coerceAtLeast(1)
        val baseTs = System.nanoTime() / 1_000L
        for (copy in 0 until n) {
            inputSequence += 1
            val stamped = state.copy(
                sequence = inputSequence,
                timestampUs = baseTs + copy,
            )
            val packet = PacketCodec.controllerInput(
                clientId = welcome.clientId,
                udpSessionToken = welcome.udpSessionToken,
                localPlayer = localPlayer,
                state = stamped,
            )
            val datagram = DatagramPacket(packet, packet.size, inputAddress, inputPort)
            inputSocket.send(datagram)
        }
    }

    fun sendKeyboard(keys: Int, localPlayer: Int = 0) {
        keyboardSequence += 1
        val packet = PacketCodec.keyboardInput(
            clientId = welcome.clientId,
            udpSessionToken = welcome.udpSessionToken,
            localPlayer = localPlayer,
            sequence = keyboardSequence,
            timestampUs = System.nanoTime() / 1_000L,
            keys = keys,
        )
        val datagram = DatagramPacket(packet, packet.size, inputAddress, inputPort)
        inputSocket.send(datagram)
    }

    /** Normalized DS bottom-screen touch (0..65535); host converts to stylus pixels. */
    fun sendTouch(x: Int, y: Int, pressed: Boolean, localPlayer: Int = 0) {
        inputSequence += 1
        val packet = PacketCodec.touchInput(
            clientId = welcome.clientId,
            udpSessionToken = welcome.udpSessionToken,
            localPlayer = localPlayer,
            sequence = inputSequence,
            timestampUs = System.nanoTime() / 1_000L,
            x = x,
            y = y,
            pressed = pressed,
        )
        val datagram = DatagramPacket(packet, packet.size, inputAddress, inputPort)
        inputSocket.send(datagram)
    }

    /** Press then release is unused for pause — clients send EmulatorControl instead. */
    fun pulseKeyboardKey(keyMask: Int, holdMs: Long = 40L) {
        sendKeyboard(keyMask)
        Thread.sleep(holdMs)
        sendKeyboard(0)
    }

    /**
     * Send ViewerHeartbeat with the latest video decode/loss stats.
     * @return frames decoded since the previous heartbeat (for stall→audio realign).
     */
    fun sendHeartbeat(): Int {
        val stats = videoPlayer?.takeHeartbeatStats()
        val frames = stats?.framesDecodedDelta ?: 0
        val loss = stats?.lossPermille ?: 0
        if (ClientFileLog.logConnections && stats != null) {
            // One line per second while Debug → Log connections is on.
            // lost/gaps > 0 correlates with green tiles; frames=0 is a video stall.
            ClientFileLog.conn(
                "net video port=${videoPlayer?.port} " +
                    "rx=${stats.packetsReceived} lost=${stats.packetsLost} " +
                    "gaps=${stats.sequenceGaps} frames=$frames " +
                    "loss=${stats.lossPermille}‰ " +
                    "decode_p95=${stats.decodeQueueP95Ms}ms decode_max=${stats.decodeQueueMaxMs}ms " +
                    "au_p95=${stats.auQueueP95Ms}ms" +
                    if (stats.pipelineDead) " dead=true" else "",
            )
        }
        control.send(
            PacketCodec.viewerHeartbeat(
                clientId = welcome.clientId,
                sequence = heartbeatSequence++,
                lossPermille = loss.coerceIn(0, 0xffff),
                framesDecodedDelta = frames.coerceIn(0, 0xffff),
                wantedTier = wantedTier,
                wantedSize = wantedSize,
                displayLayout = displayLayout,
                wantedFeel = wantedFeel,
                wantedBitrate = wantedBitrate,
                decodeQueueP95Ms = stats?.decodeQueueP95Ms ?: 0xffff,
                decodeQueueMaxMs = stats?.decodeQueueMaxMs ?: 0xffff,
                auQueueP95Ms = stats?.auQueueP95Ms ?: 0xffff,
            ),
        )
        return frames
    }

    fun sendControlsDbPull(username: String) {
        control.send(PacketCodec.controlsDbPull(username))
    }

    fun sendControlsDbPush(username: String, dbBytes: ByteArray) {
        control.send(PacketCodec.controlsDbPush(username, dbBytes))
    }

    fun sendControlPacket(packet: ByteArray) {
        control.send(packet)
    }

    /**
     * Restart Opus so audio meets the live video edge again (desktop Resync A/V).
     * Video keeps playing; host audio encode is untouched.
     */
    fun resyncAudio(): Boolean {
        val player = audioPlayer ?: return false
        ClientFileLog.conn("audio resync restart begin clientId=${welcome.clientId}")
        val ok = runCatching { player.restart() }.getOrDefault(false)
        // Preserve mute across resync (Receive audio toggle).
        if (ok && player.isMuted()) {
            player.setMuted(true)
        }
        ClientFileLog.conn("audio resync restart ${if (ok) "ok" else "failed"}")
        return ok
    }

    /**
     * Live Receive audio toggle: mute/unmute local Opus playback.
     * Does not ask the host to stop encoding (other clients / watch-local may still need it).
     */
    fun setReceiveAudio(enabled: Boolean) {
        val player = audioPlayer
        if (player != null) {
            player.setMuted(!enabled)
            ClientFileLog.conn(
                "receive audio ${if (enabled) "on" else "muted"} clientId=${welcome.clientId}",
            )
            return
        }
        if (!enabled) {
            return
        }
        val uri = media?.audioUri.orEmpty()
        if (uri.isBlank()) {
            ClientFileLog.conn("receive audio on: no audio URI from host (joined without audio)")
            return
        }
        val port = MediaUris.portFrom(uri, MediaUris.OPUS_SCHEME)
        audioPlayer = RtpOpusPlayer(port).also { it.start() }
        ClientFileLog.conn("receive audio on: started Opus :$port")
    }

    fun sendSoftKeyboardResponse(response: SoftKeyboardResponse) {
        control.send(
            PacketCodec.softKeyboardResponse(
                requestId = response.requestId,
                accepted = response.accepted,
                text = response.text,
            ),
        )
    }

    fun sendEmulatorControl(
        pause: EmulatorControlState = EmulatorControlState.Unchanged,
        fastForward: EmulatorControlState = EmulatorControlState.Unchanged,
        force: Boolean = false,
        action: Int = EmulatorControlAction.None,
    ) {
        control.send(
            PacketCodec.emulatorControl(
                clientId = welcome.clientId,
                pause = pause,
                fastForward = fastForward,
                force = force,
                action = action,
            ),
        )
    }

    fun sendDiscControl(
        gameId: String,
        action: DiscControlAction,
        discIndex: Int = 0,
    ) {
        control.send(
            PacketCodec.discControlRequest(
                gameId = gameId,
                action = action,
                discIndex = discIndex,
            ),
        )
    }

    fun sendLinkRequest(
        gameId: String,
        targetUsername: String,
        action: LinkAction,
    ) {
        control.send(
            PacketCodec.linkRequest(
                gameId = gameId,
                targetUsername = targetUsername,
                action = action,
            ),
        )
    }

    /** Non-blocking poll of the TCP control channel (SoftKeyboard / SessionEnded / …). */
    fun tryReceiveControl(timeoutMs: Int = 500): IncomingPacket? = control.tryReceive(timeoutMs)

    fun offerSoftKeyboard(request: SoftKeyboardRequest) {
        pendingSoftKeyboard.set(request)
    }

    fun takePendingSoftKeyboard(): SoftKeyboardRequest? = pendingSoftKeyboard.getAndSet(null)

    /**
     * Host is warming a new encode on [videoUri]. Bind a staging receiver; once it
     * decodes frames we ACK with MediaVideoReady so the host can drop the old path.
     * Returns false if bind failed (and NACKs the host with an empty MediaVideoReady).
     */
    fun beginVideoPending(videoUri: String): Boolean {
        if (videoUri.isBlank()) return false
        if (stagingUri == videoUri && stagingPlayer != null) return true
        clearStagingProbe()
        runCatching { stagingPlayer?.close() }
        stagingPlayer = null
        stagingUri = null
        stagingReadySent = false
        stagingLastWaitLogMs = 0L
        return try {
            val port = MediaUris.portFrom(videoUri, MediaUris.H264_SCHEME)
            if (port == videoPlayer?.port) {
                control.send(PacketCodec.mediaVideoReady(videoUri))
                stagingReadySent = true
                true
            } else {
                // Warm-decode on a headless surface so Ready means frames out, not
                // merely "UDP heard". TV used to ACK on the first keyframe AU without
                // decoding (holdAfterFirstAccessUnit), then promote left the player
                // gated to a single AU — packets arrived, frames stayed at 0.
                val player = videoPlayerForPort(port).also { it.startReceiving() }
                ClientFileLog.conn("video staging bind port=$port uri=$videoUri")
                val thread = HandlerThread("staging-probe-$port").also { it.start() }
                val reader = ImageReader.newInstance(1920, 1080, ImageFormat.PRIVATE, 3)
                reader.setOnImageAvailableListener(
                    { r -> runCatching { r.acquireLatestImage()?.close() } },
                    Handler(thread.looper),
                )
                player.attachSurface(reader.surface)
                stagingProbeThread = thread
                stagingProbeReader = reader
                stagingPlayer = player
                stagingUri = videoUri
                true
            }
        } catch (t: Throwable) {
            clearStagingProbe()
            stagingPlayer = null
            stagingUri = null
            stagingLastWaitLogMs = 0L
            // Empty URI → host aborts in-flight cutover instead of waiting out the timeout.
            runCatching { control.send(PacketCodec.mediaVideoReady("")) }
            ClientFileLog.append(
                "Video staging bind failed for $videoUri: ${t.javaClass.simpleName}: ${t.message}",
            )
            false
        }
    }

    /**
     * If staging has decoded frames, send MediaVideoReady once and return the URI.
     * Caller promotes [videoPlayer] after the host confirms via MediaEndpoint.
     */
    fun pollVideoCutoverReady(): String? {
        val uri = stagingUri ?: return null
        val staging = stagingPlayer ?: return null
        if (stagingReadySent) return null
        if (!staging.hasDecodedFrames()) {
            val now = System.currentTimeMillis()
            if (ClientFileLog.logConnections && now - stagingLastWaitLogMs >= 1_000L) {
                stagingLastWaitLogMs = now
                ClientFileLog.conn(
                    "video staging wait port=${staging.port} " +
                        "au=${staging.hasReceivedAccessUnits()} " +
                        "keyframe=${staging.hasReceivedKeyframeAccessUnit()} decoded=false",
                )
            }
            return null
        }
        return sendVideoReady(uri)
    }

    private fun sendVideoReady(uri: String): String? =
        try {
            control.send(PacketCodec.mediaVideoReady(uri))
            stagingReadySent = true
            uri
        } catch (_: Throwable) {
            null
        }

    /**
     * After host cutover completes it resends MediaEndpoint — adopt staging as the
     * live player (or rebind). Returns the player that should drive the UI.
     */
    fun promoteVideo(endpoint: MediaEndpoint): RtpVideoPlayer? {
        val uri = endpoint.videoUri
        if (uri.isBlank()) return videoPlayer
        val port = runCatching {
            MediaUris.portFrom(uri, MediaUris.H264_SCHEME)
        }.getOrNull() ?: return videoPlayer

        val staging = stagingPlayer
        if (staging != null && staging.port == port) {
            val previous = videoPlayer
            promotedProbeReader = stagingProbeReader
            promotedProbeThread = stagingProbeThread
            stagingProbeReader = null
            stagingProbeThread = null
            staging.onOutputSurfaceAttached = {
                clearPromotedProbe()
                staging.onOutputSurfaceAttached = null
            }
            videoPlayer = staging
            stagingPlayer = null
            stagingUri = null
            stagingReadySent = false
            stagingLastWaitLogMs = 0L
            runCatching { previous?.close() }
            ClientFileLog.conn("video promote staging→live port=$port")
            return videoPlayer
        }

        if (videoPlayer?.port == port) {
            clearStagingProbe()
            runCatching { stagingPlayer?.close() }
            stagingPlayer = null
            stagingUri = null
            stagingReadySent = false
            stagingLastWaitLogMs = 0L
            ClientFileLog.conn("video promote keep live port=$port")
            return videoPlayer
        }

        clearStagingProbe()
        runCatching { stagingPlayer?.close() }
        stagingPlayer = null
        stagingUri = null
        stagingReadySent = false
        stagingLastWaitLogMs = 0L
        runCatching { videoPlayer?.close() }
        videoPlayer = videoPlayerForPort(port).also { it.startReceiving() }
        ClientFileLog.conn("video rebind live port=$port")
        return videoPlayer
    }

    /**
     * Explicit Leave button path. Must run off the main thread (network I/O).
     * Returns true if ClientSessionLeave was written to the socket.
     */
    fun leave(reason: String = "client left"): Boolean {
        if (!control.isConnected()) return false
        ClientFileLog.conn("session leave clientId=${welcome.clientId} reason=$reason")
        control.send(PacketCodec.clientSessionLeave(welcome.clientId, reason))
        return true
    }

    /** Send ClientSessionLeave (best-effort) then tear down sockets/media. */
    override fun close() {
        runCatching { leave() }
        closeAfterLeave()
    }

    /** Tear down without leave — use after leave was already sent, or when the link is dead. */
    fun closeAfterLeave() {
        ClientFileLog.conn(
            "session teardown clientId=${welcome.clientId} " +
                "video=${videoPlayer != null} audio=${audioPlayer != null}",
        )
        clearStagingProbe()
        clearPromotedProbe()
        runCatching { stagingPlayer?.close() }
        stagingPlayer = null
        stagingUri = null
        stagingLastWaitLogMs = 0L
        runCatching { videoPlayer?.close() }
        runCatching { audioPlayer?.close() }
        runCatching { control.close() }
        runCatching { inputSocket.close() }
    }

    private fun clearStagingProbe() {
        runCatching { stagingProbeReader?.close() }
        stagingProbeReader = null
        stagingProbeThread?.quitSafely()
        stagingProbeThread = null
    }

    private fun clearPromotedProbe() {
        runCatching { promotedProbeReader?.close() }
        promotedProbeReader = null
        promotedProbeThread?.quitSafely()
        promotedProbeThread = null
    }

}

/**
 * Host control accept always expects GameListRequest first on a connection, then
 * ClientHello on that same socket (see host_session_helpers / session_lobby).
 */
object SessionJoiner {
    fun join(
        host: String,
        controlPort: Int,
        inputPort: Int,
        username: String,
        password: String,
        game: GameInfo,
        sessionMode: GameSessionMode = GameSessionMode.SinglePlayer,
        receiveAudio: Boolean = true,
        displayLayout: Int = DisplayLayoutPreference.Landscape.id,
        controllerName: String = "Android Touch Pad",
        controllerGuid: String = "android-touch-0",
        knownCatalogRevision: Long = 0L,
        knownBlocksRevision: Long = 0L,
        device: ClientDeviceCapabilities = ClientDeviceCapabilities(),
        onPasswordChangeRequired: (() -> String)? = null,
    ): JoinedPlaySession {
        ClientFileLog.conn(
            "join begin $host control=$controlPort input=$inputPort " +
                "user=$username game=${game.id} mode=$sessionMode audio=$receiveAudio",
        )
        val control = ControlConnection(host, controlPort)
        var videoPlayer: RtpVideoPlayer? = null
        var audioPlayer: RtpOpusPlayer? = null
        try {
            control.connect()

            control.send(PacketCodec.gameListRequest(revision = knownCatalogRevision))
            when (val catalog = control.receive()) {
                is IncomingPacket.Catalog -> { /* ok — may be unchanged */ }
                is IncomingPacket.Error -> error(catalog.value.message)
                else -> error("expected GameList before hello, got $catalog")
            }

            val controllers = listOf(
                ControllerInfo(
                    localPlayer = 0,
                    name = controllerName,
                    guid = controllerGuid,
                ),
            )
            var sessionPassword = password
            control.send(
                PacketCodec.clientHello(
                    username = username,
                    displayName = username,
                    selectedGameId = game.id,
                    sessionMode = sessionMode,
                    // Always one player: Multiplayer pairs this phone with another client.
                    requestedPlayers = 1,
                    controllers = controllers,
                    wantsVideo = true,
                    wantsAudio = receiveAudio,
                    displayLayout = displayLayout,
                    password = sessionPassword,
                    clientBlocksRevision = knownBlocksRevision,
                    device = device,
                ),
            )

            // Fresh start and seat-reconnect use the same packet order on the host.
            // PasswordChangeRequired may arrive before HostWelcome for default-password users.
            var welcome: HostWelcome? = null
            while (welcome == null) {
                when (val p = control.receive()) {
                    is IncomingPacket.Welcome -> welcome = p.value
                    is IncomingPacket.CatalogBlocks -> {
                        // Blocks refresh for this user — join already chose a game; host
                        // still rejects blocked titles on hello.
                    }
                    is IncomingPacket.Catalog -> {
                        // Legacy filtered catalog after auth — ignore on join.
                    }
                    is IncomingPacket.PasswordChangeRequired -> {
                        val changer = onPasswordChangeRequired
                            ?: error("host requires a password change")
                        val newPassword = changer().also {
                            require(it.isNotEmpty()) { "password change cancelled" }
                        }
                        control.send(
                            PacketCodec.passwordChange(
                                username = username,
                                currentPassword = sessionPassword,
                                newPassword = newPassword,
                            ),
                        )
                        sessionPassword = newPassword
                    }
                    is IncomingPacket.Error -> error(p.value.message)
                    else -> error("expected HostWelcome, got $p")
                }
            }
            ClientFileLog.conn("join welcome clientId=${welcome.clientId}")
            val seats = when (val p = control.receive()) {
                is IncomingPacket.Seats -> p.value
                is IncomingPacket.Error -> error(p.value.message)
                else -> error("expected SeatAssignment, got $p")
            }
            val ready = when (val p = control.receive()) {
                is IncomingPacket.Ready -> p.value
                is IncomingPacket.Error -> error(p.value.message)
                else -> error("expected SessionReady, got $p")
            }

            var media: MediaEndpoint? = null
            var starting: SessionStarting? = null

            // Bind media UDP as soon as MediaEndpoint arrives so we catch the first packets.
            // SoftKeyboardRequest can arrive early; stash it for the play loop.
            var earlySoftKeyboard: SoftKeyboardRequest? = null
            while (starting == null) {
                when (val p = control.receive()) {
                    is IncomingPacket.Media -> {
                        media = p.value
                        if (videoPlayer == null && p.value.videoUri.isNotBlank()) {
                            val port = MediaUris.portFrom(p.value.videoUri, MediaUris.H264_SCHEME)
                            videoPlayer = rtpVideoPlayerFor(port, device.deviceClass)
                                .also { it.startReceiving() }
                            ClientFileLog.conn("join video bind port=$port uri=${p.value.videoUri}")
                        }
                        if (receiveAudio && audioPlayer == null && p.value.audioUri.isNotBlank()) {
                            val port = MediaUris.portFrom(p.value.audioUri, MediaUris.OPUS_SCHEME)
                            audioPlayer = RtpOpusPlayer(port).also { it.start() }
                            ClientFileLog.conn("join audio bind port=$port uri=${p.value.audioUri}")
                        }
                    }
                    is IncomingPacket.Starting -> starting = p.value
                    is IncomingPacket.SoftKeyboard -> earlySoftKeyboard = p.value
                    is IncomingPacket.Error -> error(p.value.message)
                    is IncomingPacket.Ended -> error("session ended early: ${p.value.reason}")
                    else -> { /* ignore unknown */ }
                }
            }

            val inputSocket = DatagramSocket()
            ClientFileLog.conn(
                "join ready clientId=${welcome.clientId} " +
                    "inputLocal=${inputSocket.localPort} → $host:$inputPort",
            )
            return JoinedPlaySession(
                host = host,
                controlPort = controlPort,
                inputPort = inputPort,
                welcome = welcome,
                seats = seats,
                ready = ready,
                starting = starting,
                media = media,
                device = device,
                videoPlayer = videoPlayer,
                audioPlayer = audioPlayer,
                control = control,
                inputSocket = inputSocket,
                inputAddress = InetAddress.getByName(host),
            ).also { joined ->
                joined.displayLayout = displayLayout
                earlySoftKeyboard?.let { joined.offerSoftKeyboard(it) }
                // Ownership transferred — do not close in finally.
                videoPlayer = null
                audioPlayer = null
            }
        } catch (t: Throwable) {
            ClientFileLog.conn("join failed: ${t.message ?: t}")
            runCatching { videoPlayer?.close() }
            runCatching { audioPlayer?.close() }
            runCatching { control.close() }
            throw t
        }
    }
}
