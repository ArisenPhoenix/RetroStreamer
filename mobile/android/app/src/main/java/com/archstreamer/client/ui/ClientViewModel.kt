package com.archstreamer.client.ui

import android.app.Application
import android.content.res.Configuration
import android.hardware.input.InputManager
import android.os.Handler
import android.os.Looper
import android.view.KeyEvent
import android.view.MotionEvent
import android.widget.Toast
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewModelScope
import com.archstreamer.client.AndroidDeviceProfile
import com.archstreamer.client.SessionKeepAliveService
import com.archstreamer.client.connection.ConnectionSettings
import com.archstreamer.client.connection.ConnectionStore
import com.archstreamer.client.connection.ConnectionType
import com.archstreamer.client.connection.HostConnection
import com.archstreamer.client.connection.HostRoute
import com.archstreamer.client.connection.WireGuardTunnels
import com.archstreamer.client.connection.WstunnelProcess
import com.archstreamer.client.clientInputPolicyFor
import com.archstreamer.client.cadence.CadenceControlsStore
import com.archstreamer.client.media.RtpVideoPlayer
import com.archstreamer.client.net.ArtFetcher
import com.archstreamer.client.net.CatalogFetcher
import com.archstreamer.client.net.ClientFileLog
import com.archstreamer.client.net.ControlConnection
import com.archstreamer.client.net.DiscoveredHost
import com.archstreamer.client.net.HostAddresses
import com.archstreamer.client.net.HostDiscovery
import com.archstreamer.client.net.JoinedPlaySession
import com.archstreamer.client.net.RemoteHost
import com.archstreamer.client.net.RemoteHostPortBlock
import com.archstreamer.client.net.SessionJoiner
import com.archstreamer.client.pair.PairClient
import com.archstreamer.client.pair.PairListenSession
import com.archstreamer.client.pair.PairProfile
import com.archstreamer.client.pair.PairQr
import com.archstreamer.client.pair.PairServer
import com.archstreamer.client.pair.PairTarget
import com.archstreamer.client.protocol.IncomingPacket
import com.archstreamer.client.protocol.PacketCodec
import com.archstreamer.client.protocol.ClientDeviceCapabilities
import com.archstreamer.client.protocol.ControllerState
import com.archstreamer.client.protocol.DisplayLayoutPreference
import com.archstreamer.client.protocol.DiscControlAction
import com.archstreamer.client.protocol.DsScreenLayout
import com.archstreamer.client.protocol.EmulatorControlAction
import com.archstreamer.client.protocol.EmulatorControlState
import com.archstreamer.client.protocol.GameInfo
import com.archstreamer.client.protocol.GameSessionMode
import com.archstreamer.client.protocol.LinkAction
import com.archstreamer.client.protocol.LinkStatus
import com.archstreamer.client.protocol.MediaQualityTier
import com.archstreamer.client.protocol.MediaStreamBitrate
import com.archstreamer.client.protocol.MediaStreamFeel
import com.archstreamer.client.protocol.MediaStreamSize
import com.archstreamer.client.protocol.Protocol
import com.archstreamer.client.protocol.SoftKeyboardRequest
import com.archstreamer.client.protocol.SoftKeyboardResponse
import com.archstreamer.client.protocol.systemSupportsLink
import com.archstreamer.client.ui.games.GamesRow
import com.archstreamer.client.ui.games.RECENTS_GROUP
import com.archstreamer.client.ui.games.gamesCursor
import com.archstreamer.client.ui.games.gamesRows
import com.archstreamer.client.ui.games.stepGamesCursor
import com.archstreamer.client.ui.menu.AppMenu
import com.archstreamer.client.ui.menu.MenuEffect
import com.archstreamer.client.ui.menu.MenuNavigator
import com.archstreamer.client.ui.menu.MenuOption
import com.archstreamer.client.ui.menu.MenuSection
import com.archstreamer.client.ui.menu.NavDir
import com.archstreamer.client.ui.menu.NavOutcome
import kotlin.math.roundToInt
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import java.io.File
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

/** Mirrors the desktop GUI top-level tabs (client-only subset). */
enum class NavSection(val title: String) {
    Client("Client"),
    Remote("Remote"),
    Games("Games"),
    Stream("Stream"),
    Controls("Controls"),
    GameOptions("Game Options"),
    Profile("Profile"),
    Settings("Settings"),

    /** Session actions (pause, fast-forward, resync, leave) — only while connected. */
    Session("Session"),
}

sealed interface ClientActivityEffect {
    data object LaunchPairQrScanner : ClientActivityEffect
    data object LaunchConnectionQrScanner : ClientActivityEffect
    data object RequestTunnelPermission : ClientActivityEffect
}

class ClientViewModel(application: Application) : AndroidViewModel(application) {
    private val prefs = application.getSharedPreferences(PREFS_NAME, Application.MODE_PRIVATE)
    private val hostConnection = HostConnection(
        tunnels = WireGuardTunnels(application),
        carrier = WstunnelProcess(
            binary = File(application.applicationInfo.nativeLibraryDir, WstunnelProcess.LIBRARY_NAME),
            log = ClientFileLog::append,
        ),
        storage = ConnectionStore(prefs),
        log = ClientFileLog::conn,
        warn = { text ->
            viewModelScope.launch(Dispatchers.Main) {
                Toast.makeText(application, text, Toast.LENGTH_LONG).show()
            }
        },
    )
    /**
     * Opened on first use, which is never during construction.
     *
     * A TV has about five seconds to put a focusable window up before the input dispatcher
     * declares the app unresponsive, and cold start here already sits close to that. Opening
     * the controls database — and migrating it — in front of the first frame spent that
     * budget on work no frame needs.
     */
    private val cadenceControls: CadenceControlsStore by lazy {
        CadenceControlsStore(getApplication())
    }
    private val buttonMapFile =
        File(application.filesDir, ControllerMapDocument.FILE_NAME)

    // Seeded without touching SQLite: SharedPreferences mirrors every overlay profile, and
    // the legacy file still holds the button map on a profile that has not synced. The
    // stored copies replace both from [adoptStoredControls] a beat later.
    private var overlayProfiles = OverlayProfileStore.loadAll(prefs).toMutableMap()
    private var stickClickDwellMs = OverlayProfileStore.loadStickClickDwellMs(prefs)
    private var buttonMapDocument =
        if (buttonMapFile.isFile) ControllerMapStore.load(buttonMapFile) else ControllerMapDocument()
    private var passwordChangeLatch: java.util.concurrent.CountDownLatch? = null
    @Volatile private var passwordChangeResult: String = ""

    private val _state = MutableStateFlow(initialUiState())
    val state: StateFlow<UiState> = _state.asStateFlow()

    private fun initialUiState(): UiState {
        val host = prefs.getString(KEY_HOST, "").orEmpty()
        val controlPort = prefs.getString(KEY_CONTROL_PORT, Protocol.DEFAULT_CONTROL_PORT.toString())
            .orEmpty()
            .ifBlank { Protocol.DEFAULT_CONTROL_PORT.toString() }
        val inputPort = prefs.getString(KEY_INPUT_PORT, Protocol.DEFAULT_INPUT_PORT.toString())
            .orEmpty()
            .ifBlank { Protocol.DEFAULT_INPUT_PORT.toString() }
        val username = prefs.getString(KEY_USERNAME, "").orEmpty().let { raw ->
            if (raw.equals(PLACEHOLDER_USERNAME, ignoreCase = true)) {
                prefs.edit().remove(KEY_USERNAME).apply()
                ""
            } else {
                raw
            }
        }
        val base = UiState(
            client = ClientState(
                host = host,
                altHost = prefs.getString(KEY_ALT_HOST, "").orEmpty(),
                connection = hostConnection.load(),
            ),
            remote = RemoteState(
                sshHost = prefs.getString(KEY_REMOTE_SSH_HOST, "").orEmpty(),
                sshUser = prefs.getString(KEY_REMOTE_SSH_USER, "").orEmpty(),
                sshPort = prefs.getString(KEY_REMOTE_SSH_PORT, "22").orEmpty().ifBlank { "22" },
                directory = prefs.getString(KEY_REMOTE_DIRECTORY, "").orEmpty(),
                romRoot = prefs.getString(KEY_REMOTE_ROM_ROOT, "").orEmpty(),
                hostConfig = normalizeRemoteHostConfig(
                    prefs.getString(KEY_REMOTE_HOST_CONFIG, "").orEmpty(),
                ),
                binary = prefs.getString(KEY_REMOTE_BINARY, "host_runner").orEmpty()
                    .ifBlank { "host_runner" },
                startScript = prefs.getString(KEY_REMOTE_START_SCRIPT, "").orEmpty(),
                gpu = prefs.getString(KEY_REMOTE_GPU, "").orEmpty(),
                extraArgs = prefs.getString(KEY_REMOTE_EXTRA_ARGS, "").orEmpty(),
                baseControlPort = prefs.getString(
                    KEY_REMOTE_BASE_CONTROL,
                    Protocol.DEFAULT_CONTROL_PORT.toString(),
                ).orEmpty().ifBlank { Protocol.DEFAULT_CONTROL_PORT.toString() },
                baseInputPort = prefs.getString(
                    KEY_REMOTE_BASE_INPUT,
                    Protocol.DEFAULT_INPUT_PORT.toString(),
                ).orEmpty().ifBlank { Protocol.DEFAULT_INPUT_PORT.toString() },
                trackedControlPort = prefs.getInt(KEY_REMOTE_TRACKED_CONTROL, 0),
            ),
            games = GamesState(
                recentGameIds = loadRecentGameIds(host, controlPort),
            ),
            stream = StreamState(
                quality = qualityFromPrefs(),
                bitrate = bitrateFromPrefs(),
                size = sizeFromPrefs(),
                feel = feelFromPrefs(),
            ),
            controls = ControlsState(
                editingOverlayFamily = OverlaySystemFamily.Standard,
                editingOverlayProfile = overlayProfiles[OverlaySystemFamily.Standard]
                    ?: OverlayProfile.DEFAULT,
                editingMapProfile = buttonMapDocument.profile(ControllerMapFamily.Standard),
                stickClickDwellMs = stickClickDwellMs,
                usePhysicalController = resolveInitialPreferPhysical(),
            ),
            profile = ProfileState(
                username = username,
                hasProfileUsername = isProfileUsername(username),
            ),
            settings = SettingsState(
                controlPort = controlPort,
                inputPort = inputPort,
                logSessions = prefs.getString(KEY_LOG_SESSIONS, "3").orEmpty().ifBlank { "3" },
                logControls = prefs.getBoolean(KEY_LOG_CONTROLS, false),
                logConnections = prefs.getBoolean(KEY_LOG_CONNECTIONS, false),
            ),
        )
        val pads = PhysicalGamepad.connectedPads()
        val padConnected = pads.isNotEmpty()
        val inputPolicy = inputPolicy()
        val preferPhysical = if (inputPolicy.forcePhysicalControllerWhenConnected && padConnected) {
            true
        } else {
            base.controls.usePhysicalController
        }
        val keyboard = hardwareKeyboardPresent()
        val useKeyboard = keyboardPreference(keyboard)
        return base.copy(
            controls = base.controls.copy(
                usePhysicalController = preferPhysical,
                physicalPadConnected = padConnected,
                physicalPadLabel = pads.firstOrNull()?.name.orEmpty(),
                physicalInputActive = preferPhysical &&
                    padConnected &&
                    !base.controls.overlayEditing,
                hasKeyboardActive = keyboard,
                useKeyboard = useKeyboard,
                keyboardInputActive = useKeyboard && keyboard,
            ),
        )
    }

    private inline fun updateClient(transform: ClientState.() -> ClientState) {
        _state.update { it.copy(client = it.client.transform()) }
    }

    private inline fun updateRemote(transform: RemoteState.() -> RemoteState) {
        _state.update { it.copy(remote = it.remote.transform()) }
    }

    private inline fun updateGames(transform: GamesState.() -> GamesState) {
        _state.update { it.copy(games = it.games.transform()) }
    }

    private inline fun updateStream(transform: StreamState.() -> StreamState) {
        _state.update { it.copy(stream = it.stream.transform()) }
    }

    private inline fun updateControls(transform: ControlsState.() -> ControlsState) {
        _state.update { it.copy(controls = it.controls.transform()) }
    }

    private inline fun updateGameOptions(transform: GameOptionsState.() -> GameOptionsState) {
        _state.update { it.copy(gameOptions = it.gameOptions.transform()) }
    }

    private inline fun updateProfile(transform: ProfileState.() -> ProfileState) {
        _state.update { it.copy(profile = it.profile.transform()) }
    }

    private inline fun updateSettings(transform: SettingsState.() -> SettingsState) {
        _state.update { it.copy(settings = it.settings.transform()) }
    }

    private inline fun updateSession(transform: SessionState.() -> SessionState) {
        _state.update { it.copy(session = it.session.transform()) }
    }

    private val _menuEffects = MutableSharedFlow<MenuEffect>(extraBufferCapacity = 8)
    /**
     * Drawer open/close and IME focus — the only parts of navigation the composition has
     * to perform. Focus itself lives in [UiState.menu].
     */
    val menuEffects: SharedFlow<MenuEffect> = _menuEffects.asSharedFlow()
    private val _activityEffects = MutableSharedFlow<ClientActivityEffect>(extraBufferCapacity = 4)
    val activityEffects: SharedFlow<ClientActivityEffect> = _activityEffects.asSharedFlow()
    private val textCursorByField = mutableMapOf<String, Int>()

    private var session: JoinedPlaySession? = null
    private var pairListenSession: PairListenSession? = null
    private var pairRelayJob: Job? = null
    /** Open control TCP after Connect (Users-tab Connected) until play/disconnect. */
    private var lobbyPresence: ControlConnection? = null
    /** In-flight ControlsDb reply while playing (session control loop delivers it). */
    private val controlsSyncWaiter =
        AtomicReference<CompletableDeferred<IncomingPacket>?>(null)
    private var inputJob: Job? = null
    private var heartbeatJob: Job? = null
    private var controlJob: Job? = null
    private var artJob: Job? = null
    private var connectionSecretJob: Job? = null
    private var discoveryJob: Job? = null
    private var menuPauseJob: Job? = null
    private var overlayEditPauseJob: Job? = null
    private var ffJob: Job? = null
    /** Debounce brief L2/R2/Space releases so F1 is not toggled every flicker. */
    private var ffHoldReleaseJob: Job? = null
    /** Emulator control commands are order-sensitive toggle wrappers on the host. */
    private val emulatorControlSendMutex = Mutex()
    /** Last effective FF On/Off sent to the host (latch ∨ hold). */
    private var lastSentFf: Boolean? = null
    private var lastFfSendAtMs: Long = 0L
    /** Play-menu / switch latch — stays until the user turns it off. */
    private var ffMenuLatched = false
    /** Keyboard F / overlay / remapped pad hold. */
    private var ffHoldPressed = false
    /** Next FF send should force host apply (stuck Custom@200% recovery). */
    private var ffForceNextSend = false
    /**
     * False until the first decoded video frame. Ignores hold edges during stream
     * init so startup noise cannot poke Ryujinx F1 before client/host agree on Off.
     */
    private var ffInputArmed = false
    private var lastAvResyncAtMs: Long = 0L
    /** Desktop client_app: ≥3 zero-frame heartbeats → realign audio when frames return. */
    private var zeroFrameStreak = 0
    private var audioRealignAfterVideoStall = false
    /** Ignore pre-first-frame zeros (stream still starting). */
    private var everDecodedVideoFrames = false
    private var latestPad = ControllerState()
    /** Last overlay/physical pad logged while [SettingsState.logControls] is on (dedupe spam). */
    private var lastLoggedSourcePad: ControllerState? = null
    /** Held RemotedKey bits (desktop remoted keyboard subset). */
    private val remotedKeysHeld = AtomicInteger(0)
    /** Keyboard gameplay keys merged into the pad while playing. */
    private val keyboardButtonBits = AtomicInteger(0)
    private var menuHatUp = false
    private var menuHatDown = false
    private var menuHatLeft = false
    private var menuHatRight = false
    /** Stylus samples from the UI thread; drained on the input IO loop (avoid NetworkOnMainThread). */
    private val pendingDsTouches =
        java.util.concurrent.ConcurrentLinkedQueue<Triple<Int, Int, Boolean>>()

    private val padPipeline = MappedPadPipeline(
        map = {
            val family = if (_state.value.playing) {
                sessionFamily
            } else {
                _state.value.controls.editingOverlayFamily
            }
            mapProfileFor(family)
        },
        sink = { swapped ->
            latestPad = swapped
            val p = mapProfileFor(
                if (_state.value.playing) sessionFamily else _state.value.controls.editingOverlayFamily,
            )
            logControlPad(
                "pad",
                swapped,
                "swapNw=${p.swapNw} swapSe=${p.swapSe}",
            )
        },
        onMenu = { toggleMenuDrawer() },
        onFfHold = { held -> setFastForwardHold(held) },
        onScreenSwap = { triggerScreenSwap() },
    )

    private val physicalPad = PhysicalPadController(padPipeline)
    private val overlayPad = OverlayPadController(padPipeline)

    /** Physical KeyEvent/MotionEvent tracker (same remaps as overlay via [padPipeline]). */
    private val gamepadTracker: PhysicalGamepadTracker get() = physicalPad.gamepadTracker

    private val inputManager = application.getSystemService(InputManager::class.java)
    private val inputDeviceListener = object : InputManager.InputDeviceListener {
        override fun onInputDeviceAdded(deviceId: Int) = refreshPhysicalPads()
        override fun onInputDeviceRemoved(deviceId: Int) = refreshPhysicalPads()
        override fun onInputDeviceChanged(deviceId: Int) = refreshPhysicalPads()
    }
    /**
     * Play-drawer open state from the UI. Pause is absolute:
     * wantPaused = menuDrawerOpen && !overlayEditing
     * (control editing briefly relaxes pause so the editor can capture a real frame).
     */
    private var menuDrawerOpen = false
    /**
     * After Back opens the drawer, a second Back parks focus on the hamburger
     * (exit arm). A third Back with this set lets the Activity finish.
     */
    private var backMenuChromeFocused = false
    /** Last pause On/Off actually sent — dedupe only, never used to invert. */
    private var lastSentMenuPause: Boolean? = null
    /** Live session system key — used to resolve Auto layout and apply live edits. */
    private var sessionSystemKey: String? = null
    private var sessionFamily: OverlaySystemFamily = OverlaySystemFamily.Standard
    private var discoveryAttempts: Int = 0

    init {
        ClientFileLog.init(application)
        ClientFileLog.logConnections = prefs.getBoolean(KEY_LOG_CONNECTIONS, false)
        inputManager?.registerInputDeviceListener(
            inputDeviceListener,
            Handler(Looper.getMainLooper()),
        )
        startHostDiscovery()
        // The controls store, its one-off tidy-up and its migrations, all off the first frame.
        viewModelScope.launch(Dispatchers.IO) {
            pruneTypedUsernameRows(cadenceControls)
            val overlays = loadOverlayProfiles()
            val map = loadButtonMapDocument()
            withContext(Dispatchers.Main) { adoptStoredControls(overlays, map) }
        }
        viewModelScope.launch {
            val secret = withContext(Dispatchers.IO) { hostConnection.loadSecret() }
            // Unless one was typed or scanned while the key store was opening.
            updateConnection { if (wstunnelSecret.isEmpty()) copy(wstunnelSecret = secret) else this }
        }
        refreshTunnelAccess()
        viewModelScope.launch {
            var wasPlaying = false
            state.collect { snap ->
                if (snap.playing == wasPlaying) return@collect
                wasPlaying = snap.playing
                val app = getApplication<Application>()
                if (snap.playing) {
                    val title = snap.games.selected?.title()
                        ?: snap.status.removePrefix("Playing ").takeIf { it.isNotBlank() }
                    // Android refuses this in the background, where the app is when a game
                    // starts while the user is turning on a tunnel in WireGuard.
                    runCatching { SessionKeepAliveService.start(app, title) }.onFailure {
                        ClientFileLog.append("keep-alive not started: ${it.message ?: it}")
                    }
                } else {
                    SessionKeepAliveService.stop(app)
                }
            }
        }
    }

    private fun profileFor(family: OverlaySystemFamily): OverlayProfile =
        overlayProfiles[family] ?: OverlayProfile.DEFAULT

    private fun mapProfileFor(family: OverlaySystemFamily): ControllerMapProfile =
        buttonMapDocument.profile(OverlaySystemFamily.toMapFamily(family))

    /**
     * Real save-profile username from SharedPreferences.
     * Rejects blank and the legacy "android" placeholder (never a valid save profile).
     */
    private fun profileUsernameOrNull(): String? {
        val raw = prefs.getString(KEY_USERNAME, "").orEmpty().trim()
        return raw.takeIf { isProfileUsername(it) }
    }

    private fun requireProfileUsername(): String =
        profileUsernameOrNull()
            ?: error("Set a save-profile username on the Profile tab first")

    /**
     * The username allowed to own rows in the local store.
     *
     * A name is not a profile until a host has accepted it with its password, so typing one
     * saves nothing — earlier builds wrote a row per keystroke and left "b", "br", "bra"
     * behind. Rows that already exist are proof in themselves: they could only have been
     * written by a connect, a pull, or an edit made after one.
     */
    private fun storedProfileUsernameOrNull(): String? {
        val username = profileUsernameOrNull() ?: return null
        if (confirmedUsernames().any { it.equals(username, ignoreCase = true) }) return username
        return username.takeIf { cadenceControls.hasControls(it) }
    }

    private fun confirmedUsernames(): Set<String> =
        prefs.getStringSet(KEY_CONFIRMED_USERS, emptySet()).orEmpty()

    /** The host accepted this name and password: from here it may keep controls of its own. */
    private fun confirmProfileUsername(username: String) {
        if (!isProfileUsername(username)) return
        val known = confirmedUsernames()
        if (known.any { it.equals(username, ignoreCase = true) }) return
        prefs.edit().putStringSet(KEY_CONFIRMED_USERS, known + username).apply()
        logControl("profile $username confirmed by host; controls can be saved")
    }

    /**
     * One-off tidy-up of the rows those keystroke writes left behind. Runs before anything
     * reads the store, so a half-typed name cannot pass as a profile this session.
     */
    private fun pruneTypedUsernameRows(store: CadenceControlsStore) {
        if (prefs.getBoolean(KEY_TYPED_ROWS_PRUNED, false)) return
        val removed = store.pruneTypedPrefixRows(profileUsernameOrNull())
        prefs.edit().putBoolean(KEY_TYPED_ROWS_PRUNED, true).apply()
        if (removed > 0) {
            ClientFileLog.append("Controls store: dropped $removed half-typed profile rows")
        }
    }

    private fun loadOverlayProfiles(): Map<OverlaySystemFamily, OverlayProfile> {
        val username = storedProfileUsernameOrNull()
        if (username != null) {
            cadenceControls.findControls(username, CadenceControlsStore.KIND_OVERLAY_PROFILES)
                ?.let { json ->
                    OverlayProfileStore.decodeDocument(json)?.let { profiles ->
                        stickClickDwellMs = OverlayProfileStore.stickClickDwellMsFromDocument(json)
                        OverlayProfileStore.saveStickClickDwellMs(prefs, stickClickDwellMs)
                        return profiles
                    }
                }
            // One-shot import from SharedPreferences → SQL for this profile.
            val fromPrefs = OverlayProfileStore.loadAll(prefs)
            persistOverlayProfiles(fromPrefs, username)
            return fromPrefs
        }
        return OverlayProfileStore.loadAll(prefs)
    }

    private fun persistOverlayProfiles(
        profiles: Map<OverlaySystemFamily, OverlayProfile> = overlayProfiles,
        username: String? = storedProfileUsernameOrNull(),
    ) {
        OverlayProfileStore.saveAll(prefs, profiles)
        OverlayProfileStore.saveStickClickDwellMs(prefs, stickClickDwellMs)
        if (username == null) return
        val json = OverlayProfileStore.encodeDocument(profiles, stickClickDwellMs)
        cadenceControls.upsertControls(
            username = username,
            kind = CadenceControlsStore.KIND_OVERLAY_PROFILES,
            documentJson = json,
            version = OverlayProfileStore.DOCUMENT_VERSION,
        )
    }

    private fun reloadControlsFromLocalStore() {
        adoptStoredControls(loadOverlayProfiles(), loadButtonMapDocument())
    }

    /** Take the copies read out of the controls store and show them on the Controls tab. */
    private fun adoptStoredControls(
        overlays: Map<OverlaySystemFamily, OverlayProfile>,
        map: ControllerMapDocument,
    ) {
        overlayProfiles = overlays.toMutableMap()
        buttonMapDocument = map
        val family = _state.value.controls.editingOverlayFamily
        _state.update {
            it.copy(controls = it.controls.copy(editingOverlayProfile = overlayProfiles[family] ?: OverlayProfile.DEFAULT, editingMapProfile = buttonMapDocument.profile(
                    OverlaySystemFamily.toMapFamily(family),
                ), stickClickDwellMs = stickClickDwellMs))
        }
    }

    private fun loadButtonMapDocument(): ControllerMapDocument {
        val username = storedProfileUsernameOrNull()
        if (username != null) {
            cadenceControls.findControls(username)?.let { json ->
                return runCatching { ControllerMapStore.decode(json) }
                    .getOrDefault(ControllerMapDocument())
            }

            // One-shot import from legacy filesDir JSON, then stop relying on the file.
            if (buttonMapFile.isFile) {
                val loaded = ControllerMapStore.load(buttonMapFile)
                cadenceControls.upsertControls(
                    username = username,
                    documentJson = ControllerMapStore.encode(loaded),
                    version = loaded.version,
                )
                return loaded
            }

            // First run: migrate overlay face swaps into the portable document.
            var doc = ControllerMapDocument()
            var changed = false
            OverlaySystemFamily.entries.forEach { family ->
                val overlay = overlayProfiles[family] ?: return@forEach
                if (!overlay.swapNw && !overlay.swapSe) return@forEach
                val mapFamily = OverlaySystemFamily.toMapFamily(family)
                val profile = doc.profile(mapFamily).copy(
                    swapNw = overlay.swapNw,
                    swapSe = overlay.swapSe,
                )
                doc = doc.withProfile(mapFamily, profile)
                changed = true
            }
            if (changed) {
                persistButtonMapDocument(doc, username)
            }
            return doc
        }

        if (buttonMapFile.isFile) {
            return ControllerMapStore.load(buttonMapFile)
        }
        return ControllerMapDocument()
    }

    private fun persistButtonMapDocument(
        document: ControllerMapDocument = buttonMapDocument,
        username: String? = storedProfileUsernameOrNull(),
    ) {
        if (username == null) return
        cadenceControls.upsertControls(
            username = username,
            documentJson = ControllerMapStore.encode(document),
            version = document.version,
        )
    }

    /**
     * When a custom overlay is saved, mirror remappable control Actions into the shared
     * button-map document (cadence user_controls) so desktop can reuse the same remaps.
     */
    private fun syncButtonMapRemapsFromItems(family: OverlaySystemFamily, items: List<OverlayItem>) {
        fun storedAction(kind: OverlayControlKind): ControllerMapAction {
            val item = items.firstOrNull { it.kind == kind } ?: return ControllerMapAction.Default
            if (item.action == OverlayAction.Default || item.resolvedAction() == kind.defaultAction) {
                return ControllerMapAction.Default
            }
            return overlayActionToMapAction(item.resolvedAction())
        }
        val mapFamily = OverlaySystemFamily.toMapFamily(family)
        val current = buttonMapDocument.profile(mapFamily)
        val next = current.copy(
            select = storedAction(OverlayControlKind.Select),
            start = storedAction(OverlayControlKind.Start),
            l = storedAction(OverlayControlKind.ShoulderL),
            r = storedAction(OverlayControlKind.ShoulderR),
            l2 = storedAction(OverlayControlKind.ShoulderL2),
            r2 = storedAction(OverlayControlKind.ShoulderR2),
            l3 = storedAction(OverlayControlKind.LeftStick),
            r3 = storedAction(OverlayControlKind.RightStick),
        )
        buttonMapDocument = buttonMapDocument.withProfile(mapFamily, next)
        persistButtonMapDocument()
        _state.update {
            if (it.controls.editingOverlayFamily == family) it.copy(controls = it.controls.copy(editingMapProfile = next)) else it
        }
    }

    private fun overlayActionToMapAction(action: OverlayAction): ControllerMapAction = when (action) {
        OverlayAction.Default -> ControllerMapAction.Default
        OverlayAction.ButtonA -> ControllerMapAction.A
        OverlayAction.ButtonB -> ControllerMapAction.B
        OverlayAction.ButtonX -> ControllerMapAction.X
        OverlayAction.ButtonY -> ControllerMapAction.Y
        OverlayAction.ButtonL -> ControllerMapAction.L
        OverlayAction.ButtonR -> ControllerMapAction.R
        OverlayAction.ButtonL2 -> ControllerMapAction.L2
        OverlayAction.ButtonR2 -> ControllerMapAction.R2
        OverlayAction.Select -> ControllerMapAction.Select
        OverlayAction.Start -> ControllerMapAction.Start
        OverlayAction.Menu -> ControllerMapAction.Menu
        OverlayAction.LeftStick -> ControllerMapAction.LeftStick
        OverlayAction.RightStick -> ControllerMapAction.RightStick
        OverlayAction.FastForward -> ControllerMapAction.FastForward
        OverlayAction.ScreenSwap -> ControllerMapAction.ScreenSwap
    }

    private fun updateEditingMapProfile(transform: (ControllerMapProfile) -> ControllerMapProfile) {
        if (profileUsernameOrNull() == null) return
        val overlayFamily = _state.value.controls.editingOverlayFamily
        val mapFamily = OverlaySystemFamily.toMapFamily(overlayFamily)
        val next = transform(mapProfileFor(overlayFamily))
        buttonMapDocument = buttonMapDocument.withProfile(mapFamily, next)
        persistButtonMapDocument()
        // Mirror face swaps into overlay prefs so touch pad matches physical feel.
        val overlay = profileFor(overlayFamily).copy(swapNw = next.swapNw, swapSe = next.swapSe)
        overlayProfiles[overlayFamily] = overlay
        OverlayProfileStore.save(prefs, overlayFamily, overlay)
        persistOverlayProfiles()
        _state.update {
            val live = !it.playing || sessionFamily == overlayFamily
            it.copy(
                controls = it.controls.copy(
                    editingMapProfile = next,
                    editingOverlayProfile = overlay,
                    swapNw = if (live) next.swapNw else it.controls.swapNw,
                    swapSe = if (live) next.swapSe else it.controls.swapSe,
                ),
            )
        }
        applyLiveOverlayFrom(overlayFamily, overlay)
    }

    private fun applyLiveOverlayFrom(family: OverlaySystemFamily, profile: OverlayProfile) {
        if (!_state.value.playing || family != sessionFamily) return
        val orientation = _state.value.controls.overlayOrientation
        val mapProfile = mapProfileFor(family)
        updateControls {
            copy(
                padLayout = profile.resolveLayout(sessionSystemKey),
                overlayOpacity = profile.clampedOpacity(),
                swapNw = mapProfile.swapNw,
                swapSe = mapProfile.swapSe,
                overlayItems = profile.resolveItems(sessionSystemKey, orientation),
            )
        }
    }

    private fun publishEditing(family: OverlaySystemFamily) {
        val profile = profileFor(family)
        val mapProfile = mapProfileFor(family)
        val snap = _state.value
        val orientation = snap.controls.overlayOrientation
        updateControls {
            copy(
                editingOverlayFamily = family,
                editingOverlayProfile = profile,
                editingMapProfile = mapProfile,
                overlayItems = if (snap.playing) {
                    overlayItems
                } else {
                    profile.resolveItems(null, orientation)
                },
            )
        }
    }

    /** Keep play / editor items in sync with phone rotation. */
    fun setOverlayOrientation(isPortrait: Boolean) {
        val orientation = OverlayOrientation.fromPortrait(isPortrait)
        val snap = _state.value
        if (snap.controls.overlayOrientation == orientation) return
        if (snap.controls.overlayEditing) {
            // Persist current draft into the orientation we're leaving, then show the other.
            val leaving = snap.controls.overlayOrientation
            val landscape = if (leaving == OverlayOrientation.Landscape) {
                snap.controls.overlayItems
            } else {
                snap.controls.overlayEditLandscape
            }
            val portrait = if (leaving == OverlayOrientation.Portrait) {
                snap.controls.overlayItems
            } else {
                snap.controls.overlayEditPortrait
            }
            val preset = profileFor(snap.controls.editingOverlayFamily)
                .resolveLayout(if (snap.playing) sessionSystemKey else null)
                .let { OverlayPresets.forLayout(it) }
            val nextLandscape = landscape.ifEmpty { preset }
            val nextPortrait = portrait.ifEmpty { preset }
            val shown = when (orientation) {
                OverlayOrientation.Landscape -> nextLandscape
                OverlayOrientation.Portrait -> nextPortrait
            }
            updateControls { copy(overlayOrientation = orientation, overlayEditLandscape = nextLandscape, overlayEditPortrait = nextPortrait, overlayItems = shown) }
            return
        }
        val family = if (snap.playing) sessionFamily else snap.controls.editingOverlayFamily
        val profile = profileFor(family)
        val systemKey = if (snap.playing) sessionSystemKey else null
        updateControls { copy(overlayOrientation = orientation, overlayItems = profile.resolveItems(systemKey, orientation)) }
    }

    fun setEditingOverlayFamily(family: OverlaySystemFamily) {
        publishEditing(family)
    }

    fun setOverlayLayoutMode(mode: OverlayLayoutMode) {
        updateEditingProfile { profile ->
            when {
                mode == OverlayLayoutMode.Custom && profile.custom == null -> profile
                else -> profile.copy(layoutMode = mode)
            }
        }
    }

    fun setOverlaySwapNw(value: Boolean) {
        updateEditingMapProfile { it.copy(swapNw = value) }
    }

    fun setOverlaySwapSe(value: Boolean) {
        updateEditingMapProfile { it.copy(swapSe = value) }
    }

    fun setStickClickDwellMs(value: Float) {
        val ms = OverlayProfile.clampStickClickDwellMs(value.roundToInt())
        if (ms == stickClickDwellMs) return
        stickClickDwellMs = ms
        updateControls { copy(stickClickDwellMs = ms) }
        persistOverlayProfiles()
    }

    fun setOverlayOpacity(value: Float) {
        updateEditingProfile {
            it.copy(opacity = value.coerceIn(OverlayProfile.MIN_OPACITY, OverlayProfile.MAX_OPACITY))
        }
    }

    fun clearOverlayCustom() {
        updateEditingProfile { profile ->
            profile.copy(
                custom = null,
                layoutMode = if (profile.layoutMode == OverlayLayoutMode.Custom) {
                    OverlayLayoutMode.Auto
                } else {
                    profile.layoutMode
                },
            )
        }
    }

    fun resetOverlayProfile() {
        if (profileUsernameOrNull() == null) return
        val family = _state.value.controls.editingOverlayFamily
        OverlayProfileStore.reset(prefs, family)
        overlayProfiles[family] = OverlayProfile.DEFAULT
        persistOverlayProfiles()
        publishEditing(family)
        applyLiveOverlayFrom(family, OverlayProfile.DEFAULT)
        if (!_state.value.playing) {
            val orientation = _state.value.controls.overlayOrientation
            updateControls { copy(overlayItems = OverlayProfile.DEFAULT.resolveItems(null, orientation)) }
        }
    }

    /** Enter layout editor (play drawer or Controls). Edits the active family. */
    fun beginOverlayEdit() {
        if (profileUsernameOrNull() == null) return
        val snap = _state.value
        val family = if (snap.playing) sessionFamily else snap.controls.editingOverlayFamily
        val profile = profileFor(family)
        val systemKey = if (snap.playing) sessionSystemKey else null
        val preset = OverlayPresets.forLayout(profile.resolveLayout(systemKey))
        val landscape = profile.custom?.landscape?.ifEmpty { null } ?: preset
        val portrait = profile.custom?.portrait?.ifEmpty { null } ?: preset
        val orientation = snap.controls.overlayOrientation
        val shown = when (orientation) {
            OverlayOrientation.Landscape -> landscape
            OverlayOrientation.Portrait -> portrait
        }
        if (snap.playing) {
            menuPauseJob?.cancel()
            menuPauseJob = null
            overlayEditPauseJob?.cancel()
            menuDrawerOpen = false
            _menuEffects.tryEmit(MenuEffect.CloseDrawer)
        }
        _state.update {
            it.copy(
                section = if (it.playing) NavSection.Games else it.section,
                controls = it.controls.copy(
                    overlayEditing = true,
                    overlayEditNaming = false,
                    editingOverlayFamily = family,
                    editingOverlayProfile = profile,
                    overlayEditLandscape = landscape,
                    overlayEditPortrait = portrait,
                    overlayItems = shown,
                    overlayEditNameDraft = profile.custom?.name
                        ?: OverlayCustomLayout.DEFAULT_NAME,
                ),
            )
        }
        if (snap.playing) {
            // Controls replaces the video surface; keep the stream live briefly so the
            // editor has a real frame behind the overlay before we pause gameplay.
            pushEmulatorControls(pause = false, force = true)
            overlayEditPauseJob = viewModelScope.launch {
                delay(OVERLAY_EDIT_PAUSE_DELAY_MS)
                val current = _state.value
                if (current.playing && current.controls.overlayEditing) {
                    pushEmulatorControls(pause = true, force = true)
                }
            }
        } else {
            syncMenuPause()
        }
        refreshPhysicalPads()
    }

    fun updateOverlayItems(items: List<OverlayItem>) {
        if (!_state.value.controls.overlayEditing) return
        val clamped = items.map { it.clamped() }
        _state.update { snap ->
            when (snap.controls.overlayOrientation) {
                OverlayOrientation.Landscape -> snap.copy(controls = snap.controls.copy(overlayItems = clamped, overlayEditLandscape = clamped))
                OverlayOrientation.Portrait -> snap.copy(controls = snap.controls.copy(overlayItems = clamped, overlayEditPortrait = clamped))
            }
        }
    }

    /** Done in the visual editor → name (or rename) the single custom slot. */
    fun finishOverlayEdit() {
        val snap = _state.value
        if (!snap.controls.overlayEditing) return
        // Flush current orientation into the draft pair.
        val landscape = if (snap.controls.overlayOrientation == OverlayOrientation.Landscape) {
            snap.controls.overlayItems
        } else {
            snap.controls.overlayEditLandscape
        }
        val portrait = if (snap.controls.overlayOrientation == OverlayOrientation.Portrait) {
            snap.controls.overlayItems
        } else {
            snap.controls.overlayEditPortrait
        }
        val existingName = profileFor(snap.controls.editingOverlayFamily).custom?.name
            ?: OverlayCustomLayout.DEFAULT_NAME
        updateControls { copy(overlayEditNaming = true, overlayEditNameDraft = existingName, overlayEditLandscape = landscape, overlayEditPortrait = portrait) }
    }

    fun setOverlayEditNameDraft(value: String) {
        updateControls { copy(overlayEditNameDraft = value.take(OverlayCustomLayout.MAX_NAME_LEN)) }
    }

    fun cancelOverlayEditNaming() {
        updateControls { copy(overlayEditNaming = false) }
    }

    fun confirmOverlayEditName() {
        val name = _state.value.controls.overlayEditNameDraft
        saveOverlayCustom(name)
    }

    private fun saveOverlayCustom(rawName: String) {
        if (profileUsernameOrNull() == null) return
        val snap = _state.value
        if (!snap.controls.overlayEditing) return
        val family = snap.controls.editingOverlayFamily
        val custom = OverlayCustomLayout(
            name = rawName,
            landscape = snap.controls.overlayEditLandscape,
            portrait = snap.controls.overlayEditPortrait,
        ).let { it.copy(name = it.clampedName()) }
        val next = profileFor(family).copy(
            layoutMode = OverlayLayoutMode.Custom,
            custom = custom,
        )
        overlayProfiles[family] = next
        OverlayProfileStore.save(prefs, family, next)
        persistOverlayProfiles()
        syncButtonMapRemapsFromItems(family, custom.itemsFor(snap.controls.overlayOrientation))
        _state.update {
            it.copy(controls = it.controls.copy(overlayEditing = false, overlayEditNaming = false, editingOverlayProfile = next, overlayItems = next.resolveItems(
                    if (it.playing) sessionSystemKey else null,
                    it.controls.overlayOrientation,
                ), overlayEditNameDraft = custom.name))
        }
        applyLiveOverlayFrom(family, next)
        if (snap.playing) {
            overlayEditPauseJob?.cancel()
            overlayEditPauseJob = null
            returnToPlay()
        } else {
            syncMenuPause()
        }
        refreshPhysicalPads()
    }

    /** Discard in-progress editor without saving. */
    fun cancelOverlayEdit() {
        val snap = _state.value
        if (!snap.controls.overlayEditing) return
        val family = snap.controls.editingOverlayFamily
        val profile = profileFor(family)
        _state.update {
            it.copy(controls = it.controls.copy(overlayEditing = false, overlayEditNaming = false, overlayItems = profile.resolveItems(
                    if (it.playing) sessionSystemKey else null,
                    it.controls.overlayOrientation,
                )))
        }
        if (snap.playing) {
            overlayEditPauseJob?.cancel()
            overlayEditPauseJob = null
            returnToPlay()
        } else {
            syncMenuPause()
        }
        refreshPhysicalPads()
    }

    /**
     * Prefer a USB/Bluetooth pad over the touch overlay.
     * Face swaps and other control config still apply to the physical pad.
     * When enabled with no pad attached, the overlay stays as fallback.
     */
    fun setUsePhysicalController(enabled: Boolean) {
        prefs.edit().putBoolean(KEY_USE_PHYSICAL, enabled).apply()
        refreshPhysicalPads(preferPhysical = enabled)
        if (!enabled) {
            gamepadTracker.reset()
            latestPad = ControllerState()
        }
    }

    /**
     * Let the keyboard play games, the pad's switch for the other device you can hold.
     * Off leaves it as a typing and menu device; the game hears nothing from it.
     */
    fun setUseKeyboard(enabled: Boolean) {
        prefs.edit().putBoolean(KEY_USE_KEYBOARD, enabled).apply()
        if (!enabled) {
            clearKeyboardButtons()
            clearRemotedKeys()
        }
        refreshPhysicalPads()
    }

    fun refreshPhysicalPads(preferPhysical: Boolean = _state.value.controls.usePhysicalController) {
        val pads = PhysicalGamepad.connectedPads()
        val connected = pads.isNotEmpty()
        val label = pads.firstOrNull()?.name.orEmpty()
        val editing = _state.value.controls.overlayEditing
        val inputPolicy = inputPolicy()
        val effectivePreferPhysical =
            if (inputPolicy.forcePhysicalControllerWhenConnected && connected) true else preferPhysical
        val active = effectivePreferPhysical && connected && !editing
        val wasActive = _state.value.controls.physicalInputActive
        // Once seen, a keyboard stays seen: see [ControlsState.hasKeyboardActive].
        val keyboard = _state.value.controls.hasKeyboardActive || hardwareKeyboardPresent()
        val useKeyboard = keyboardPreference(keyboard)
        val before = _state.value.controls
        updateControls { copy(usePhysicalController = effectivePreferPhysical, physicalPadConnected = connected, physicalPadLabel = label, physicalInputActive = active, hasKeyboardActive = keyboard, useKeyboard = useKeyboard, keyboardInputActive = useKeyboard && keyboard) }
        if (wasActive != active) {
            gamepadTracker.reset()
            latestPad = ControllerState()
        }
        // A single connect can fire a burst of device callbacks; only say something when
        // the answer actually moved.
        if (before.physicalPadConnected != connected ||
            before.physicalPadLabel != label ||
            before.physicalInputActive != active ||
            before.usePhysicalController != effectivePreferPhysical ||
            before.hasKeyboardActive != keyboard ||
            before.keyboardInputActive != (useKeyboard && keyboard)
        ) {
            logControl(
                "devices pads=${pads.map { it.name }} keyboard=$keyboard " +
                    "keyboardPlays=${useKeyboard && keyboard}",
            )
        }
    }

    /**
     * A keypress from something you can type on. Called for every key event, before anyone
     * decides what it means, because this is the one signal a dozing Bluetooth keyboard
     * cannot hide from.
     */
    fun noteKeyboardUse(event: KeyEvent) {
        if (_state.value.controls.hasKeyboardActive) return
        if (!isTypingKeyboardDeviceId(event.deviceId)) return
        val useKeyboard = keyboardPreference(detected = true)
        updateControls {
            copy(
                hasKeyboardActive = true,
                useKeyboard = useKeyboard,
                keyboardInputActive = useKeyboard,
            )
        }
        logControl("keyboard active device=${event.deviceId} plays=$useKeyboard")
    }

    /**
     * The switch when it has been set, otherwise whether a keyboard is there at all — an
     * unanswered question follows the hardware, so one that turns up later works without
     * a trip to the menu.
     */
    private fun keyboardPreference(detected: Boolean): Boolean =
        if (prefs.contains(KEY_USE_KEYBOARD)) {
            prefs.getBoolean(KEY_USE_KEYBOARD, detected)
        } else {
            detected
        }

    /**
     * Device list first, then the platform's own answer: some Bluetooth keyboards do not
     * report an alphabetic [android.view.InputDevice], but do flip the configuration.
     * Re-read on device add / remove / change and on configuration change.
     */
    private fun hardwareKeyboardPresent(): Boolean {
        if (hardwareKeyboardConnected()) return true
        val config = getApplication<Application>().resources.configuration
        return config.keyboard == Configuration.KEYBOARD_QWERTY &&
            config.hardKeyboardHidden == Configuration.HARDKEYBOARDHIDDEN_NO
    }

    fun requestPlayMenu() {
        if (inputPolicy().useTvPlayMenu) {
            openTvPlayMenu()
            return
        }
        _menuEffects.tryEmit(MenuEffect.OpenDrawer)
    }

    private fun openTvPlayMenu() {
        val snap = _state.value
        if (menuDrawerOpen && snap.playPaneVisible()) return
        val target = if (snap.playing && !snap.playPaneVisible()) {
            NavSection.Controls
        } else {
            snap.section
        }
        markPaneOpening(target)
        menuDrawerOpen = true
        backMenuChromeFocused = false
        clearRemotedKeys()
        clearKeyboardButtons()
        resetMenuHats()
        gamepadTracker.reset()
        latestPad = ControllerState()
        _state.update {
            it.copy(
                section = target,
                menu = MenuNavigator.atDrawer(menuSections(it), target),
            )
        }
        syncMenuPause()
    }

    /**
     * Menu — the PS button, the Xbox button, whatever the pad calls it — is the whole
     * menu's on / off switch.
     *
     * Off means every part of it: while playing that is the settings pane as well as the
     * drawer, so one press puts the game back however deep in the menu the cursor was.
     * Offline there is nothing behind the pane, so the drawer is all there is to close.
     */
    private fun toggleMenuDrawer() {
        val snap = _state.value
        if (!menuDrawerOpen && !snap.playPaneVisible()) {
            requestPlayMenu()
            return
        }
        if (menuDrawerOpen) _menuEffects.tryEmit(MenuEffect.CloseDrawer)
        returnToPlay()
    }

/**
 * System / TV remote Back (not D-pad Left). Accidental-exit guard:
 * 1) dismiss OSK / dialogs / overlay editor, or stop typing in a field
 * 2) leave in-play settings panes back to the game
 * 3) step out of a section's options back to the drawer
 * 4) if menu closed → open menu
 * 5) if menu open but hamburger not focused → focus hamburger
 * 6) if hamburger already focused → return false (Activity finishes)
 *
 * Menu is the whole menu's on / off instead (see [toggleMenuDrawer]).
 */
fun handleSystemBack(): Boolean {
    val snap = _state.value
    if (snap.session.softKeyboard != null) {
        cancelSoftKeyboard()
        return true
    }
    if (snap.profile.forcePasswordChange) {
        cancelForcePasswordChange()
        return true
    }
    if (snap.controls.overlayEditNaming) {
        cancelOverlayEditNaming()
        return true
    }
    if (snap.controls.overlayEditing) {
        cancelOverlayEdit()
        return true
    }
    if (snap.menu.editing) {
        onMenuLeaveOption()
        return true
    }
    if (snap.playPaneVisible()) {
        backMenuChromeFocused = false
        returnToPlay()
        return true
    }
    if (snap.menu.inOptions) {
        backMenuChromeFocused = false
        onMenuLeaveOption()
        return true
    }
    if (!menuDrawerOpen) {
        backMenuChromeFocused = false
        requestPlayMenu()
        return true
    }
    if (!backMenuChromeFocused) {
        backMenuChromeFocused = true
        _menuEffects.tryEmit(MenuEffect.FocusHamburger)
        return true
    }
    backMenuChromeFocused = false
    return false
}

/** True while Back has parked focus on the hamburger (exit arm). */
fun isBackMenuChromeFocused(): Boolean = backMenuChromeFocused

fun clearBackMenuChromeFocus() {
    backMenuChromeFocused = false
}

    /**
     * True when the section/option model owns directional input rather than the game:
     * the drawer is open, there is no live play surface, or a settings pane covers it.
     * Dialogs and the overlay editor keep their own input.
     */
    private fun menuOwnsInput(snap: UiState = _state.value): Boolean {
        if (snap.session.softKeyboard != null) return false
        if (snap.profile.forcePasswordChange) return false
        if (snap.controls.overlayEditing || snap.controls.overlayEditNaming) return false
        return menuDrawerOpen || !snap.playing || snap.playPaneVisible()
    }

    /** @return true if consumed as physical play input. */
    fun onMenuHomeKeyEvent(event: KeyEvent): Boolean {
        if (event.action != KeyEvent.ACTION_DOWN && event.action != KeyEvent.ACTION_UP) {
            return true
        }
        if (event.action == KeyEvent.ACTION_DOWN && event.repeatCount == 0) {
            toggleMenuDrawer()
        }
        return true
    }

    /** @return true if consumed as physical play input. */
    fun onGamepadKeyEvent(event: KeyEvent): Boolean {
        logPadKey(event)
        if (menuOwnsInput()) return handleMenuGamepadKey(event)
        if (!_state.value.controls.physicalInputActive) return false
        return gamepadTracker.handleKeyEvent(event)
    }

    /**
     * Name every pad key press when Log controls is on. A Menu button that reports an
     * unexpected code — or one the system swallows before we see it — is otherwise
     * invisible.
     */
    private fun logPadKey(event: KeyEvent) {
        if (!_state.value.settings.logControls) return
        if (event.action != KeyEvent.ACTION_DOWN || event.repeatCount > 0) return
        ClientFileLog.append(
            "ctrl: pad key ${KeyEvent.keyCodeToString(event.keyCode)} " +
                "(${event.keyCode}) device=${event.deviceId}",
        )
    }

    /** @return true if consumed as physical play input. */
    fun onGamepadMotionEvent(event: MotionEvent): Boolean {
        if (menuOwnsInput()) return handleMenuGamepadMotion(event)
        if (!_state.value.controls.physicalInputActive) return false
        return gamepadTracker.handleMotionEvent(event)
    }

    /**
     * Hardware keyboard / TV remote.
     *
     * Priority:
     * 1. Soft keyboard dialog up → leave keys alone (Enter/Backspace type in the OSK).
     * 2. Menu owns input (drawer open, offline, or a settings pane over play) -> navigate.
     * 3. Otherwise -> Backspace opens menu; arrows = joypad D-pad; P/F toggle
     *    emulator controls, Space holds FF, and Enter/... may be remoted,
     *    unless the keyboard has been switched off for games
     *    ([ControlsState.keyboardInputActive]).
     *
     * Events from a real [PhysicalGamepad] device are left to [onGamepadKeyEvent]
     * (MainActivity routes those first).
     */
    fun onPlayKeyEvent(event: KeyEvent): Boolean {
        val snap = _state.value
        // OSK owns Enter/Backspace/letters while its dialog is showing.
        if (snap.session.softKeyboard != null) return false
        if (event.action != KeyEvent.ACTION_DOWN && event.action != KeyEvent.ACTION_UP) {
            return false
        }
        val down = event.action == KeyEvent.ACTION_DOWN
        val edge = down && event.repeatCount == 0
        val keyCode = event.keyCode
        val fromPad = PhysicalGamepad.isGameControllerDeviceId(event.deviceId)

        if (menuOwnsInput(snap)) {
            // Pads already had their turn in [onGamepadKeyEvent].
            if (fromPad) return false
            return handleMenuKey(event, edge)
        }
        if (!snap.playing) return false
        // Pad devices: only Backspace opens the menu from this path; face/D-pad stay on tracker.
        if (fromPad) {
            if (keyCode == KeyEvent.KEYCODE_DEL) {
                if (edge) requestPlayMenu()
                return true
            }
            return false
        }

        if (isMenuHomeKey(keyCode)) {
            if (edge) toggleMenuDrawer()
            return true
        }

        // Backspace → play menu (never remoted on mobile while playing).
        if (keyCode == KeyEvent.KEYCODE_DEL) {
            if (edge) requestPlayMenu()
            return true
        }

        // Keyboard switched off for games: it still types and still opens the menu, the
        // game just never hears it. A TV remote is not a keyboard, so its ring and OK are
        // untouched — that is the only way to play on a TV.
        if (!snap.controls.keyboardInputActive && isTypingKeyboardDeviceId(event.deviceId)) {
            return false
        }

        // Gameplay keyboard keys → joypad buttons for the game.
        keyboardGameplayButtonMask(keyCode)?.let { mask ->
            setKeyboardButton(mask, down)
            return true
        }

        // F toggles the FF latch. Space below is the hold-to-FF key.
        if (keyCode == KeyEvent.KEYCODE_F) {
            if (edge) setFastForward(!snap.gameOptions.fastForward)
            return true
        }

        // Space holds EmulatorControl fast-forward (down=on, up=off).
        if (keyCode == KeyEvent.KEYCODE_SPACE) {
            setFastForwardHold(down)
            return true
        }

        // P -> one-shot PauseToggle (host F5). Not absolute On/Off - melonDS/Ryujinx
        // F5 is a toggle; absolute + host cache desyncs when a tap misses (FF is fine
        // because Space is a hold). Menu pause switch still uses absolute setPaused.
        if (keyCode == KeyEvent.KEYCODE_P) {
            if (edge) {
                triggerPauseToggle()
            }
            return true
        }

        val bit = remotedKeyBitFromAndroidKeyCode(keyCode) ?: return false
        setRemotedKey(bit, down)
        return true
    }

    fun isPhysicalGamepadDevice(deviceId: Int): Boolean =
        PhysicalGamepad.isGameControllerDeviceId(deviceId)

    // ---- Section / option navigation -------------------------------------------------

    private var menuBuiltFor: UiState? = null
    private var menuBuilt: List<MenuSection> = emptyList()

    /**
     * The menu for [snap], assembled once per state.
     *
     * [UiState] is immutable, so instance identity is a sound cache key, and the drawer,
     * the option pane and the key handlers then share a single build instead of each doing
     * their own. Main thread only.
     */
    fun menuFor(snap: UiState): List<MenuSection> {
        if (menuBuiltFor === snap) return menuBuilt
        val built = AppMenu.sections(snap, this)
        menuBuiltFor = snap
        menuBuilt = built
        return built
    }

    private fun menuSections(snap: UiState = _state.value): List<MenuSection> = menuFor(snap)

    private fun deviceProfile(): AndroidDeviceProfile =
        AndroidDeviceProfile.from(getApplication<Application>())

    private fun inputPolicy() =
        clientInputPolicyFor(deviceProfile().deviceClass)

    private fun clientDeviceCapabilities(): ClientDeviceCapabilities {
        return deviceProfile().toCapabilities()
    }

    /** True when there is a cursor to move: the drawer is up, or we are inside options. */
    private fun menuCursorActive(snap: UiState = _state.value): Boolean =
        menuDrawerOpen || snap.menu.inOptions

    /** Anything on screen that a direction can move: the menu columns or the Games list. */
    private fun navCursorActive(snap: UiState = _state.value): Boolean =
        menuCursorActive(snap) || gamesPaneOwnsCursor(snap)

    /**
     * One door for every direction, whoever sent it: a pad's d-pad — which arrives as hat
     * axes on most pads and as DPAD keys on others — a keyboard's arrows, or a remote's
     * ring. Whatever owns the cursor answers; nothing about the device reaches past here.
     */
    fun onNavDirection(dir: NavDir): Boolean {
        if (gamesPaneOwnsCursor()) return onGamesDirection(dir)
        return onMenuDirection(dir)
    }

    /** Select, from a pad's South, a remote's OK, or Enter. */
    fun onNavActivate(): Boolean {
        if (gamesPaneOwnsCursor()) return onGamesActivate()
        return onMenuActivate()
    }

    /** @return true when the menu consumed the direction. */
    fun onMenuDirection(dir: NavDir): Boolean {
        val snap = _state.value
        if (snap.menu.editing) return false
        // Drawer closed with no option cursor (the Games list): leave input to the pane.
        if (!menuCursorActive(snap)) return false
        val started = System.nanoTime()
        val outcome = MenuNavigator.move(menuSections(snap), snap.menu, dir) ?: return false
        applyMenuOutcome(outcome)
        logSlowNav(dir.name, started)
        return true
    }

    /** South / Enter: enter a section from the drawer, or fire the focused option. */
    fun onMenuActivate(): Boolean {
        val snap = _state.value
        if (snap.menu.editing) return false
        if (!menuCursorActive(snap)) return false
        val started = System.nanoTime()
        val outcome = MenuNavigator.activate(menuSections(snap), snap.menu) ?: return false
        applyMenuOutcome(outcome)
        logSlowNav("activate", started)
        return true
    }

    /**
     * Menu work that outlasts a frame, so a "navigation feels slow" report can be pinned on
     * this side or on rendering. Covers building the menu, the move and publishing state —
     * not the recomposition that follows.
     */
    private fun logSlowNav(what: String, startedNanos: Long) {
        val spentMs = (System.nanoTime() - startedNanos) / 1_000_000
        if (spentMs >= 8) logControl("nav $what took ${spentMs}ms")
    }

    private var paneOpenedSection: NavSection? = null
    private var paneOpenedNanos = 0L

    /** Stamps a section entry so [notePaneShown] can report the wait that is felt. */
    private fun markPaneOpening(section: NavSection) {
        paneOpenedSection = section
        paneOpenedNanos = System.nanoTime()
    }

    /** The option pane finished composing for [section] after being entered. */
    fun notePaneShown(section: NavSection) {
        if (paneOpenedSection != section) return
        paneOpenedSection = null
        val spentMs = (System.nanoTime() - paneOpenedNanos) / 1_000_000
        logControl("pane $section shown after ${spentMs}ms")
    }

    /** Cost of materialising one section's rows, separate from composing them. */
    fun noteOptionsBuilt(section: NavSection, rows: Int, startedNanos: Long) {
        val spentMs = (System.nanoTime() - startedNanos) / 1_000_000
        if (spentMs >= 4) logControl("options $section rows=$rows built in ${spentMs}ms")
    }

    /**
     * The Games pane runs its own cursor: the section owns no options because the catalog
     * is not a fixed list, so directions and Select belong to the list while it is up.
     */
    private fun gamesPaneOwnsCursor(snap: UiState = _state.value): Boolean =
        !menuDrawerOpen &&
            !snap.playing &&
            snap.connected &&
            snap.section == NavSection.Games

    /**
     * Up/Down walk the rows, wrapping at the ends.
     *
     * Right goes forwards like it does in the options pane: it opens a closed group, else
     * takes the next row. Left is the way to the filter once there is text to edit, and the
     * way back to the drawer from the filter itself or from an empty one.
     */
    private fun onGamesDirection(dir: NavDir): Boolean {
        val snap = _state.value
        val rows = gamesRows(snap.games)
        val here = gamesCursor(rows, snap.games.cursorKey) ?: return false
        when (dir) {
            NavDir.Up, NavDir.Down -> {
                val next = stepGamesCursor(rows, here.key, dir) ?: return true
                updateGames { copy(cursorKey = next.key) }
                logControl("games cursor $dir → ${next.key}")
            }
            NavDir.Right ->
                if (here is GamesRow.Header && !here.expanded) {
                    toggleSystemExpanded(here.system)
                } else {
                    stepGamesCursor(rows, here.key, NavDir.Down)?.let { next ->
                        updateGames { copy(cursorKey = next.key) }
                    }
                }
            NavDir.Left ->
                if ((here is GamesRow.Header || here is GamesRow.Entry) && snap.games.filter.isNotEmpty()) {
                    updateGames { copy(cursorKey = GamesRow.FILTER_KEY) }
                } else {
                    if (inputPolicy().useTvPlayMenu) {
                        onTvOfflineMenuShown()
                    } else {
                        _menuEffects.tryEmit(MenuEffect.OpenDrawer)
                    }
                }
        }
        return true
    }

    /** Select: flip Multiplayer, type in the filter, open or close a group, or start the game. */
    private fun onGamesActivate(): Boolean {
        val snap = _state.value
        val rows = gamesRows(snap.games)
        when (val here = gamesCursor(rows, snap.games.cursorKey)) {
            null -> return false
            is GamesRow.Multiplayer -> setMultiplayer(!snap.games.multiplayer)
            is GamesRow.Filter -> {
                updateGames { copy(filterEditing = true) }
                _menuEffects.tryEmit(MenuEffect.FocusField(GamesRow.FILTER_KEY))
            }
            is GamesRow.Header -> toggleSystemExpanded(here.system)
            is GamesRow.Entry -> startGame(here.game)
        }
        return true
    }

    /**
     * Type-to-filter.
     *
     * With a keyboard attached the letters go to the filter from anywhere in the list, and
     * Backspace trims it before it counts as stepping out. Without one the filter is
     * reached by moving up to it, which is what raises the on-screen keyboard.
     */
    private fun handleGamesTyping(event: KeyEvent): Boolean {
        val snap = _state.value
        if (!snap.controls.hasKeyboardActive) return false
        val down = event.action == KeyEvent.ACTION_DOWN
        if (event.keyCode == KeyEvent.KEYCODE_DEL) {
            val filter = snap.games.filter
            if (filter.isEmpty()) return false
            if (down) onFilterChange(filter.dropLast(1))
            return true
        }
        val typed = printableTextChar(event.unicodeChar) ?: return false
        if (down) onFilterChange(snap.games.filter + typed)
        return true
    }

    /**
     * The Multiplayer switch on the Games pane. On, games start in Multiplayer with this
     * phone as one player, and the list keeps only games that take two or more.
     */
    fun setMultiplayer(enabled: Boolean) {
        val snap = _state.value
        // A start under way already sent its mode; flipping now would only mislead.
        if (snap.busy || snap.games.multiplayer == enabled) return
        updateGames { copy(multiplayer = enabled) }
        logControl("games multiplayer=$enabled")
    }

    /** The Games filter gained or lost IME focus (touch, or [MenuEffect.FocusField]). */
    fun onGamesFilterFocus(focused: Boolean) {
        if (_state.value.games.filterEditing == focused) return
        updateGames { copy(filterEditing = focused) }
    }

    /** Touch on a row puts the cursor there, so the pad carries on from what was tapped. */
    fun onGamesRowTouched(rowKey: String) {
        updateGames { copy(cursorKey = rowKey) }
    }

    /** East / B: stop typing, else step back out to the drawer column. */
    fun onMenuLeaveOption(): Boolean {
        val outcome = MenuNavigator.leaveOptions(_state.value.menu) ?: return false
        applyMenuOutcome(outcome)
        return true
    }

    /** The real text field gained or lost IME focus (touch, or [MenuEffect.FocusField]). */
    fun onMenuFieldFocus(optionId: String, focused: Boolean) {
        _state.update { snap ->
            val menu = snap.menu
            when {
                focused -> snap.copy(
                    menu = menu.copy(
                        inOptions = true,
                        section = snap.section,
                        optionId = optionId,
                        editing = true,
                    ),
                )
                menu.editing && menu.optionId == optionId ->
                    snap.copy(menu = menu.copy(editing = false))
                else -> snap
            }
        }
    }

    /** Touch moved the cursor: keep the model in step with the finger. */
    fun onMenuOptionTouched(optionId: String) {
        _state.update {
            it.copy(menu = it.menu.copy(inOptions = true, section = it.section, optionId = optionId))
        }
    }

    /** Drawer entry tapped: show the pane and drop the cursor on its first option. */
    fun openSectionFromDrawer(section: NavSection) {
        markPaneOpening(section)
        selectSection(section)
        val snap = _state.value
        val first = menuSections(snap).firstOrNull { it.id == section }?.firstFocusableId()
        _state.update {
            it.copy(
                menu = it.menu.copy(
                    inOptions = first != null,
                    section = section,
                    optionId = first.orEmpty(),
                    editing = false,
                ),
            )
        }
    }

    /** TV offline uses a permanent section rail, not a modal drawer. */
    fun onTvOfflineMenuShown() {
        menuDrawerOpen = true
        backMenuChromeFocused = false
        clearRemotedKeys()
        clearKeyboardButtons()
        resetMenuHats()
        _state.update { snap ->
            if (snap.menu.inOptions || snap.menu.section == snap.section) {
                snap
            } else {
                snap.copy(menu = MenuNavigator.atDrawer(menuSections(snap), snap.section))
            }
        }
    }

    /** Touch/remote click on the permanent TV rail: show pane and keep cursor on rail. */
    fun selectTvOfflineSection(section: NavSection) {
        markPaneOpening(section)
        selectSection(section)
        val wasMenuOpen = menuDrawerOpen
        menuDrawerOpen = section != NavSection.Games
        _state.update {
            it.copy(menu = MenuNavigator.atDrawer(menuSections(it), section))
        }
        if (_state.value.playing && wasMenuOpen != menuDrawerOpen) syncMenuPause()
    }

    private fun applyMenuOutcome(outcome: NavOutcome) {
        val before = _state.value.section
        _state.update { it.copy(menu = outcome.focus) }
        // Leaving the drawer reveals a pane, and a section with no options of its own still
        // has to become the visible one — Games owns its list instead of options, so keying
        // this off landing on an option left it unreachable.
        val entered = outcome.effect == MenuEffect.CloseDrawer
        if ((entered || outcome.focus.inOptions) && outcome.focus.section != before) {
            markPaneOpening(outcome.focus.section)
            selectSection(outcome.focus.section)
        }
        if (inputPolicy().closeMenuRailWhenEnteringGames && entered && outcome.focus.section == NavSection.Games) {
            menuDrawerOpen = false
            syncMenuPause()
        }
        outcome.effect?.let { _menuEffects.tryEmit(it) }
    }

    /** Keyboard / TV-remote keys while the menu owns input. */
    private fun handleMenuKey(event: KeyEvent, edge: Boolean): Boolean {
        val keyCode = event.keyCode
        val snap = _state.value
        val inGames = gamesPaneOwnsCursor(snap)
        if (snap.menu.editing || snap.games.filterEditing) {
            navDirForKey(keyCode)?.let { dir ->
                if (dir == NavDir.Up || dir == NavDir.Down) {
                    if (edge) {
                        leaveTextField()
                        onNavDirection(dir)
                    }
                    return true
                }
                return false
            }
            if (isMenuActivateKey(keyCode)) {
                if (edge) leaveTextField()
                return true
            }
            if (keyCode == KeyEvent.KEYCODE_ESCAPE || isMenuLeaveFieldsKey(keyCode)) {
                if (edge) leaveTextField()
                return true
            }
            if (snap.games.filterEditing && handleHardwareTextFieldKey(event, snap)) {
                return true
            }
            return false
        }
        if (handleFocusedTextFieldKey(event, snap)) return true
        if (keyCode == KeyEvent.KEYCODE_ESCAPE ||
            keyCode == KeyEvent.KEYCODE_DEL ||
            isMenuLeaveFieldsKey(keyCode)
        ) {
            if (inGames && handleGamesTyping(event)) return true
            if (edge) leaveOrCloseMenu()
            return true
        }
        if (isMenuHomeKey(keyCode)) {
            if (edge) {
                if (snap.playing) {
                    toggleMenuDrawer()
                } else {
                    onTvOfflineMenuShown()
                }
            }
            return true
        }
        navDirForKey(keyCode)?.let { dir ->
            if (!navCursorActive(snap)) return false
            if (edge) onNavDirection(dir)
            return true
        }
        if (isMenuActivateKey(keyCode)) {
            if (!navCursorActive(snap)) return false
            if (edge) onNavActivate()
            return true
        }
        if (inGames && handleGamesTyping(event)) return true
        // Swallow remoted keys so they cannot reach the host while the menu owns input.
        if (!menuDrawerOpen) return false
        return keyCode == KeyEvent.KEYCODE_F ||
            keyCode == KeyEvent.KEYCODE_P ||
            remotedKeyBitFromAndroidKeyCode(keyCode) != null
    }

    /**
     * Hardware keyboards need to type even when the platform text-input session is suppressed
     * to keep Android TV's OSK from flashing. This covers the common no-cursor edits needed by
     * connection fields; touch/phone soft-keyboard editing still goes through Compose.
     */
    private fun handleHardwareTextFieldKey(event: KeyEvent, snap: UiState): Boolean {
        if (event.action != KeyEvent.ACTION_DOWN && event.action != KeyEvent.ACTION_UP) {
            return true
        }
        val down = event.action == KeyEvent.ACTION_DOWN
        if (event.keyCode == KeyEvent.KEYCODE_DEL) {
            if (down) deleteHardwareTextFieldChar(snap, forward = false)
            return true
        }
        if (event.keyCode == KeyEvent.KEYCODE_FORWARD_DEL) {
            if (down) deleteHardwareTextFieldChar(snap, forward = true)
            return true
        }
        if (isMenuActivateKey(event.keyCode)) {
            if (down && event.repeatCount == 0) leaveTextField()
            return true
        }
        val codePoint = event.unicodeChar
        val typed = printableTextChar(codePoint) ?: return false
        if (down) appendHardwareTextFieldChar(snap, typed)
        return true
    }

    /** Start editing a focused text row as soon as a hardware keyboard types into it. */
    private fun handleFocusedTextFieldKey(event: KeyEvent, snap: UiState): Boolean {
        if (event.action != KeyEvent.ACTION_DOWN && event.action != KeyEvent.ACTION_UP) {
            return false
        }
        val option = focusedTextOption(snap) ?: return false
        val down = event.action == KeyEvent.ACTION_DOWN
        if (navDirForKey(event.keyCode) != null ||
            isMenuActivateKey(event.keyCode) ||
            event.keyCode == KeyEvent.KEYCODE_ESCAPE ||
            isMenuLeaveFieldsKey(event.keyCode)
        ) {
            return false
        }
        if (event.keyCode == KeyEvent.KEYCODE_DEL) {
            if (down) {
                _state.update { it.copy(menu = it.menu.copy(editing = true)) }
                deleteHardwareTextOptionCharAtEnd(option, forward = false)
            }
            return true
        }
        if (event.keyCode == KeyEvent.KEYCODE_FORWARD_DEL) {
            if (down) {
                _state.update { it.copy(menu = it.menu.copy(editing = true)) }
                deleteHardwareTextOptionCharAtEnd(option, forward = true)
            }
            return true
        }
        val codePoint = event.unicodeChar
        val typed = printableTextChar(codePoint) ?: return false
        if (down) {
            _state.update { it.copy(menu = it.menu.copy(editing = true)) }
            appendHardwareTextOptionCharAtEnd(option, typed)
        }
        return true
    }

    private fun printableTextChar(codePoint: Int): Char? =
        when {
            codePoint == ' '.code -> ' '
            codePoint <= ' '.code -> null
            codePoint == DELETE_CHAR -> null
            else -> codePoint.toChar()
        }

    private fun appendHardwareTextFieldChar(snap: UiState, char: Char) {
        if (snap.games.filterEditing) {
            val key = GamesRow.FILTER_KEY
            val cursor = textCursor(key, snap.games.filter)
            onFilterChange(snap.games.filter.insertAt(cursor, char))
            textCursorByField[key] = cursor + 1
            return
        }
        val option = activeTextOption(snap) ?: return
        appendHardwareTextOptionChar(option, char)
    }

    private fun deleteHardwareTextFieldChar(snap: UiState, forward: Boolean) {
        if (snap.games.filterEditing) {
            val key = GamesRow.FILTER_KEY
            val cursor = textCursor(key, snap.games.filter)
            val (next, nextCursor) = snap.games.filter.deleteAt(cursor, forward)
            if (next != snap.games.filter) onFilterChange(next)
            textCursorByField[key] = nextCursor
            return
        }
        val option = activeTextOption(snap) ?: return
        deleteHardwareTextOptionChar(option, forward)
    }

    private fun appendHardwareTextOptionChar(option: MenuOption, char: Char) {
        when (option) {
            is MenuOption.TextInput ->
                if (option.takesTyping) {
                    val cursor = textCursor(option.id, option.value)
                    option.onChange(option.value.insertAt(cursor, char))
                    textCursorByField[option.id] = cursor + 1
                }
            is MenuOption.PasswordInput -> {
                val cursor = textCursor(option.id, option.value)
                option.onChange(option.value.insertAt(cursor, char))
                textCursorByField[option.id] = cursor + 1
            }
            else -> Unit
        }
    }

    private fun deleteHardwareTextOptionChar(option: MenuOption, forward: Boolean) {
        when (option) {
            is MenuOption.TextInput ->
                if (option.takesTyping) {
                    val cursor = textCursor(option.id, option.value)
                    val (next, nextCursor) = option.value.deleteAt(cursor, forward)
                    if (next != option.value) option.onChange(next)
                    textCursorByField[option.id] = nextCursor
                }
            is MenuOption.PasswordInput -> {
                val cursor = textCursor(option.id, option.value)
                val (next, nextCursor) = option.value.deleteAt(cursor, forward)
                if (next != option.value) option.onChange(next)
                textCursorByField[option.id] = nextCursor
            }
            else -> Unit
        }
    }

    private fun appendHardwareTextOptionCharAtEnd(option: MenuOption, char: Char) {
        when (option) {
            is MenuOption.TextInput ->
                if (option.takesTyping) option.onChange(option.value + char)
            is MenuOption.PasswordInput ->
                option.onChange(option.value + char)
            else -> Unit
        }
    }

    private fun deleteHardwareTextOptionCharAtEnd(option: MenuOption, forward: Boolean) {
        if (forward) return
        when (option) {
            is MenuOption.TextInput ->
                if (option.takesTyping && option.value.isNotEmpty()) {
                    option.onChange(option.value.dropLast(1))
                }
            is MenuOption.PasswordInput ->
                if (option.value.isNotEmpty()) option.onChange(option.value.dropLast(1))
            else -> Unit
        }
    }

    private fun moveTextCursor(snap: UiState, delta: Int) {
        val key = activeTextFieldKey(snap) ?: return
        val value = activeTextFieldValue(snap) ?: return
        textCursorByField[key] = (textCursor(key, value) + delta).coerceIn(0, value.length)
    }

    private fun textCursor(key: String, value: String): Int =
        textCursorByField[key]?.coerceIn(0, value.length) ?: value.length

    private fun String.insertAt(index: Int, char: Char): String {
        val cursor = index.coerceIn(0, length)
        return substring(0, cursor) + char + substring(cursor)
    }

    private fun String.deleteAt(index: Int, forward: Boolean): Pair<String, Int> {
        val cursor = index.coerceIn(0, length)
        return if (forward) {
            if (cursor >= length) this to cursor else removeRange(cursor, cursor + 1) to cursor
        } else {
            if (cursor <= 0) this to cursor else removeRange(cursor - 1, cursor) to (cursor - 1)
        }
    }

    private fun activeTextFieldKey(snap: UiState): String? =
        if (snap.games.filterEditing) {
            GamesRow.FILTER_KEY
        } else {
            activeTextOption(snap)?.id
        }

    private fun activeTextFieldValue(snap: UiState): String? =
        if (snap.games.filterEditing) {
            snap.games.filter
        } else {
            when (val option = activeTextOption(snap)) {
                is MenuOption.TextInput -> option.value
                is MenuOption.PasswordInput -> option.value
                else -> null
            }
        }

    private fun focusedTextOption(snap: UiState): MenuOption? {
        val menu = snap.menu
        if (!menu.inOptions) return null
        return menuSections(snap)
            .firstOrNull { it.id == menu.section }
            ?.option(menu.optionId)
            ?.takeIf { it.takesTyping }
    }

    private fun activeTextOption(snap: UiState): MenuOption? =
        if (snap.menu.editing) focusedTextOption(snap) else null

    /** Give up whichever field is holding the IME. */
    private fun leaveTextField() {
        if (_state.value.games.filterEditing) {
            updateGames { copy(filterEditing = false) }
            return
        }
        onMenuLeaveOption()
    }

    private fun leaveOrCloseMenu() {
        // The Games list has no option column to step back through: it goes to the drawer.
        if (gamesPaneOwnsCursor()) {
            _menuEffects.tryEmit(MenuEffect.OpenDrawer)
            return
        }
        if (onMenuLeaveOption()) return
        if (menuDrawerOpen) _menuEffects.tryEmit(MenuEffect.CloseDrawer)
    }

    private fun handleMenuGamepadKey(event: KeyEvent): Boolean {
        if (!PhysicalGamepad.isGameControllerDeviceId(event.deviceId)) return false
        if (event.action != KeyEvent.ACTION_DOWN && event.action != KeyEvent.ACTION_UP) {
            return menuDrawerOpen
        }
        val edge = event.action == KeyEvent.ACTION_DOWN && event.repeatCount == 0
        if (handleMenuKey(event, edge)) return true
        if (_state.value.menu.editing || _state.value.games.filterEditing) return false
        // An open drawer owns the whole pad; a pane may still want the leftovers.
        return menuDrawerOpen
    }

    private fun handleMenuGamepadMotion(event: MotionEvent): Boolean {
        if (!PhysicalGamepad.isGameControllerDeviceId(event.deviceId)) return false
        val sources = event.source
        val fromStick =
            sources and android.view.InputDevice.SOURCE_JOYSTICK ==
                android.view.InputDevice.SOURCE_JOYSTICK ||
                sources and android.view.InputDevice.SOURCE_GAMEPAD ==
                android.view.InputDevice.SOURCE_GAMEPAD
        if (!fromStick) return false
        val hatX = event.getAxisValue(MotionEvent.AXIS_HAT_X)
        val hatY = event.getAxisValue(MotionEvent.AXIS_HAT_Y)
        val up = hatY < -HAT_EDGE
        val down = hatY > HAT_EDGE
        val left = hatX < -HAT_EDGE
        val right = hatX > HAT_EDGE
        // Same door as arrow keys and DPAD codes: a hat is just how this pad spells them.
        if (up && !menuHatUp) onNavDirection(NavDir.Up)
        if (down && !menuHatDown) onNavDirection(NavDir.Down)
        if (left && !menuHatLeft) onNavDirection(NavDir.Left)
        if (right && !menuHatRight) onNavDirection(NavDir.Right)
        menuHatUp = up
        menuHatDown = down
        menuHatLeft = left
        menuHatRight = right
        return true
    }

    private fun resetMenuHats() {
        menuHatUp = false
        menuHatDown = false
        menuHatLeft = false
        menuHatRight = false
    }

    private fun setRemotedKey(bit: Int, down: Boolean) {
        val next = remotedKeysHeld.updateAndGet { cur ->
            if (down) cur or bit else cur and bit.inv()
        }
        logControl(
            "keyboard remoted bit=0x${bit.toString(16)} down=$down held=0x${next.toString(16)}",
        )
    }

    private fun setKeyboardButton(mask: Int, down: Boolean) {
        val next = keyboardButtonBits.updateAndGet { cur ->
            if (down) cur or mask else cur and mask.inv()
        }
        logControl(
            "keyboard button mask=0x${mask.toString(16)} down=$down held=0x${next.toString(16)}",
        )
    }

    private fun clearRemotedKeys() {
        remotedKeysHeld.set(0)
    }

    private fun clearKeyboardButtons() {
        keyboardButtonBits.set(0)
    }

    private fun padForSend(): ControllerState {
        if (menuDrawerOpen) return ControllerState()
        val kb = keyboardButtonBits.get()
        if (kb == 0) return latestPad
        return latestPad.copy(buttons = latestPad.buttons or kb)
    }

    private fun resolveInitialPreferPhysical(): Boolean {
        if (prefs.contains(KEY_USE_PHYSICAL)) {
            return prefs.getBoolean(KEY_USE_PHYSICAL, false)
        }
        // First launch: virtual overlay unless a controller is already attached.
        val found = PhysicalGamepad.connectedPads().isNotEmpty()
        prefs.edit().putBoolean(KEY_USE_PHYSICAL, found).apply()
        return found
    }

    private fun updateEditingProfile(transform: (OverlayProfile) -> OverlayProfile) {
        if (profileUsernameOrNull() == null) return
        val family = _state.value.controls.editingOverlayFamily
        val next = transform(profileFor(family))
        overlayProfiles[family] = next
        OverlayProfileStore.save(prefs, family, next)
        persistOverlayProfiles()
        publishEditing(family)
        applyLiveOverlayFrom(family, next)
    }

    private fun qualityFromPrefs(): MediaQualityTier {
        val id = prefs.getInt(KEY_STREAM_QUALITY, MediaQualityTier.Medium.id)
        // Frame-rate ladder: collapse legacy Med-High/Very-High → High (60 fps).
        return when (id) {
            MediaQualityTier.MediumHigh.id, MediaQualityTier.VeryHigh.id -> MediaQualityTier.High
            else -> MediaQualityTier.entries.firstOrNull { it.id == id } ?: MediaQualityTier.Medium
        }
    }

    private fun bitrateFromPrefs(): MediaStreamBitrate {
        if (prefs.contains(KEY_STREAM_BITRATE)) {
            val id = prefs.getInt(KEY_STREAM_BITRATE, MediaStreamBitrate.Kbps3500.id)
            return MediaStreamBitrate.entries.firstOrNull { it.id == id }
                ?: MediaStreamBitrate.Kbps3500
        }
        // Migrate legacy combined quality pref → matching bitrate once.
        return when (prefs.getInt(KEY_STREAM_QUALITY, MediaQualityTier.Medium.id)) {
            MediaQualityTier.Low.id -> MediaStreamBitrate.Kbps800
            MediaQualityTier.MediumHigh.id -> MediaStreamBitrate.Kbps8000
            MediaQualityTier.High.id -> MediaStreamBitrate.Kbps12000
            MediaQualityTier.VeryHigh.id -> MediaStreamBitrate.Kbps25000
            else -> MediaStreamBitrate.Kbps3500
        }
    }

    private fun sizeFromPrefs(): MediaStreamSize {
        val id = prefs.getInt(KEY_STREAM_SIZE, MediaStreamSize.P540.id)
        return MediaStreamSize.entries.firstOrNull { it.id == id } ?: MediaStreamSize.P540
    }

    private fun feelFromPrefs(): MediaStreamFeel {
        val id = prefs.getInt(KEY_STREAM_FEEL, MediaStreamFeel.LowLatency.id)
        return MediaStreamFeel.entries.firstOrNull { it.id == id } ?: MediaStreamFeel.LowLatency
    }

    private fun applyStreamPrefsToSession() {
        val snap = _state.value
        session?.wantedTier = snap.stream.quality.id
        session?.wantedSize = snap.stream.size.id
        session?.wantedFeel = snap.stream.feel.id
        session?.wantedBitrate = snap.stream.bitrate.id
        // Android always requests Hybrid; portrait stacking is client-side.
        session?.displayLayout = DisplayLayoutPreference.Landscape.id
    }

    private fun streamPrefsDifferFromSession(): Boolean {
        val active = session ?: return false
        val snap = _state.value
        return active.wantedTier != snap.stream.quality.id ||
            active.wantedSize != snap.stream.size.id ||
            active.wantedFeel != snap.stream.feel.id ||
            active.wantedBitrate != snap.stream.bitrate.id
    }

    private fun commitStreamPrefsToSession(reason: String): Boolean {
        if (!streamPrefsDifferFromSession()) return false
        val snap = _state.value
        applyStreamPrefsToSession()
        ClientFileLog.conn(
            "stream settings committed ($reason): " +
                "tier=${snap.stream.quality.id} " +
                "bitrate=${snap.stream.bitrate.id} " +
                "size=${snap.stream.size.id} " +
                "feel=${snap.stream.feel.id}",
        )
        return true
    }

    private fun commitStreamPrefsIfLeaving(nextSection: NavSection?, reason: String) {
        val snap = _state.value
        if (!snap.playing || snap.section != NavSection.Stream) return
        if (nextSection == NavSection.Stream) return
        commitStreamPrefsToSession(reason)
    }

    fun selectSection(section: NavSection) {
        commitStreamPrefsIfLeaving(section, "section exit")
        if (_state.value.playing) {
            // Stay in the session — open overlay/stream/settings/remote over the play surface.
            val remoteOk =
                section == NavSection.Remote && _state.value.canAccessRemoteDuringPlay()
            if (section == NavSection.Controls ||
                section == NavSection.GameOptions ||
                section == NavSection.Stream ||
                section == NavSection.Settings ||
                section == NavSection.Session ||
                remoteOk
            ) {
                if (section == NavSection.Controls) {
                    publishEditing(sessionFamily)
                }
                _state.update { it.copy(section = section) }
                syncMenuPause()
                return
            }
            endSession()
            _state.update {
                it.copy(playing = false, games = it.games.copy(selected = null), stream = it.stream.copy(mediaHint = ""), session = it.session.copy(videoPlayer = null, softKeyboard = null))
            }
        }
        if (section == NavSection.Games && !_state.value.connected) {
            _state.update {
                it.copy(section = NavSection.Client, status = "Connect on the Client tab before browsing games.")
            }
            return
        }
        if (section == NavSection.Games) {
            // Entering the list starts at the top — Recents when there is one — rather than
            // wherever the cursor was left the last time.
            updateGames { copy(cursorKey = null, filterEditing = false) }
        }
        _state.update { it.copy(section = section) }
    }

    /** Dismiss overlay/stream settings and return to the live play surface. */
    fun returnToPlay() {
        if (!_state.value.playing) return
        val wasMenuOpen = menuDrawerOpen
        val wasMenuPaused = lastSentMenuPause == true
        overlayEditPauseJob?.cancel()
        overlayEditPauseJob = null
        menuDrawerOpen = false
        backMenuChromeFocused = false
        resetMenuHats()
        clearRemotedKeys()
        clearKeyboardButtons()
        _state.update {
            it.copy(
                section = NavSection.Games,
                // Drop the option cursor so the pad drives the game again.
                menu = it.menu.copy(inOptions = false, editing = false),
            )
        }
        if (wasMenuPaused) {
            menuPauseJob?.cancel()
            menuPauseJob = null
            pushEmulatorControls(pause = false, force = true)
            viewModelScope.launch(Dispatchers.IO) {
                delay(MENU_PAUSE_DEBOUNCE_MS + 150L)
                commitStreamPrefsToSession("return to play")
            }
        } else {
            commitStreamPrefsToSession("return to play")
            if (wasMenuOpen) syncMenuPause()
        }
    }

    fun onHostChange(value: String) {
        val host = value.trim()
        prefs.edit().putString(KEY_HOST, host).apply()
        _state.update {
            it.copy(client = it.client.copy(host = host), games = it.games.copy(recentGameIds = loadRecentGameIds(host, it.settings.controlPort)))
        }
    }

    fun onAltHostChange(value: String) {
        val trimmed = value.trim()
        // Persist blank or a valid IP; keep invalid drafts in UI until corrected.
        if (trimmed.isEmpty() || HostAddresses.looksLikeIp(trimmed)) {
            prefs.edit().putString(KEY_ALT_HOST, trimmed).apply()
        }
        updateClient { copy(altHost = value) }
    }

    private fun updateConnection(change: ConnectionSettings.() -> ConnectionSettings) {
        updateClient { copy(connection = connection.change()) }
    }

    private fun changeConnection(change: ConnectionSettings.() -> ConnectionSettings) {
        updateConnection(change)
        hostConnection.save(_state.value.client.connection)
    }

    /** Only remembers the choice: stepping through the list must not switch tunnels. */
    fun onConnectionTypeChange(type: ConnectionType) {
        changeConnection { copy(type = type) }
        updateClient { copy(connectionNote = "") }
        refreshTunnelAccess()
    }

    fun onConnectionHostChange(value: String) = changeConnection { copy(hostAddress = value) }

    fun onConnectionTunnelChange(value: String) = changeConnection { withTunnel(value) }

    fun onWstunnelUrlChange(value: String) = changeConnection { copy(wstunnelUrl = value) }

    fun onWstunnelSecretChange(value: String) {
        updateConnection { copy(wstunnelSecret = value) }
        saveConnectionSecret(value)
    }

    private fun saveConnectionSecret(value: String) {
        connectionSecretJob?.cancel()
        connectionSecretJob = viewModelScope.launch(Dispatchers.IO) {
            // Typing it saves once at the end, not once for each letter.
            delay(SECRET_SAVE_DELAY_MS)
            runCatching { hostConnection.saveSecret(value) }.onFailure {
                updateClient { copy(connectionNote = "The secret could not be saved on this device.") }
            }
        }
    }

    fun requestConnectionQrScan() {
        _activityEffects.tryEmit(ClientActivityEffect.LaunchConnectionQrScanner)
    }

    fun onConnectionScanResult(raw: String?) {
        if (raw.isNullOrBlank()) {
            updateClient { copy(connectionNote = "QR scan cancelled.") }
            return
        }
        runCatching { ConnectionSettings.fromQr(raw, _state.value.client.connection) }
            .onSuccess { scanned ->
                changeConnection { scanned }
                saveConnectionSecret(scanned.wstunnelSecret)
                updateClient { copy(connectionNote = "Connection details saved.") }
            }
            .onFailure { error ->
                updateClient { copy(connectionNote = "QR not used: ${error.message ?: error}") }
            }
    }

    fun requestTunnelPermission() {
        _activityEffects.tryEmit(ClientActivityEffect.RequestTunnelPermission)
    }

    fun refreshTunnelAccess() {
        val access = hostConnection.tunnelAccess()
        if (access != _state.value.client.tunnelAccess) updateClient { copy(tunnelAccess = access) }
    }

    fun openWireGuard() = hostConnection.openWireGuard()

    private fun showStatus(text: String) = _state.update { it.copy(status = text) }

    fun selectDiscoveredHost(host: DiscoveredHost) {
        applyDiscoveredHost(host, userSelected = true)
    }

    private fun applyDiscoveredHost(host: DiscoveredHost, userSelected: Boolean) {
        val control = host.controlPort.toString()
        val input = host.inputPort.toString()
        rememberDiscoveredSeed(host.address)
        prefs.edit()
            .putString(KEY_HOST, host.address)
            .putString(KEY_CONTROL_PORT, control)
            .putString(KEY_INPUT_PORT, input)
            .apply()
        val label = if (userSelected) {
            "Selected ${host.username} @ ${host.address}"
        } else {
            "Found ${host.username} @ ${host.address}"
        }
        _state.update {
            it.copy(
                status = if (it.connected || it.playing) it.status else label,
                client = it.client.copy(
                    host = host.address,
                    discoveryStatus = label,
                ),
                games = it.games.copy(
                    recentGameIds = loadRecentGameIds(host.address, control),
                ),
                settings = it.settings.copy(
                    controlPort = control,
                    inputPort = input,
                ),
            )
        }
    }

    private fun rememberDiscoveredSeed(address: String) {
        if (address.isBlank() || HostDiscovery.isLoopback(address)) return
        val current = loadRecentDiscoverySeeds().toMutableList()
        current.remove(address)
        current.add(0, address)
        prefs.edit()
            .putString(KEY_DISCOVERY_SEEDS, current.take(MAX_DISCOVERY_SEEDS).joinToString(","))
            .apply()
    }

    private fun loadRecentDiscoverySeeds(): List<String> =
        prefs.getString(KEY_DISCOVERY_SEEDS, "")
            .orEmpty()
            .split(',')
            .map { it.trim() }
            .filter { it.isNotEmpty() }

    private fun startHostDiscovery() {
        if (discoveryJob?.isActive == true) return
        discoveryAttempts = 0
        discoveryJob = viewModelScope.launch(Dispatchers.IO) {
            val browser = runCatching { HostDiscovery() }.getOrElse { error ->
                withContext(Dispatchers.Main) {
                    updateClient { copy(discoveryStatus = "Host search unavailable: ${error.message}") }
                }
                return@launch
            }
            try {
                withContext(Dispatchers.Main) {
                    updateClient { copy(discoveryStatus = "Looking for a host…") }
                }
                while (isActive) {
                    val playing = _state.value.playing
                    if (!playing) {
                        val saved = _state.value.client.host.trim()
                        val alt = _state.value.client.altHost.trim()
                        val seeds = linkedSetOf<String>()
                        if (saved.isNotEmpty() && !HostDiscovery.isLoopback(saved)) {
                            seeds.add(saved)
                        }
                        if (alt.isNotEmpty() &&
                            HostAddresses.looksLikeIp(alt) &&
                            !HostDiscovery.isLoopback(alt)
                        ) {
                            seeds.add(alt)
                        }
                        seeds.addAll(loadRecentDiscoverySeeds())
                        browser.setSeedHosts(seeds.toList())
                        runCatching {
                            browser.poll()
                            browser.expireOlderThan(8_000L)
                        }
                        val live = browser.hosts()
                        withContext(Dispatchers.Main) {
                            applyDiscoveryTick(live)
                        }
                    }
                    delay(1_000L)
                }
            } finally {
                browser.close()
            }
        }
    }

    /** Equal as far as the host picker is concerned: identity and ports, not freshness. */
    private fun sameHostsOnScreen(
        shown: List<DiscoveredHost>,
        live: List<DiscoveredHost>,
    ): Boolean =
        shown.size == live.size &&
            shown.indices.all { i ->
                val a = shown[i]
                val b = live[i]
                a.username == b.username &&
                    a.address == b.address &&
                    a.controlPort == b.controlPort &&
                    a.inputPort == b.inputPort
            }

    private fun applyDiscoveryTick(live: List<DiscoveredHost>) {
        // Every announce refreshes lastSeenMs, which nothing on screen reads. Publishing
        // it anyway made the state differ once a second and recomposed the whole UI —
        // including whatever field is being typed in — for a list that had not changed.
        if (!sameHostsOnScreen(_state.value.client.discoveredHosts, live)) {
            updateClient { copy(discoveredHosts = live) }
        }
        if (_state.value.playing || _state.value.busy) return

        // Discovery only lists hosts. IP/ports stay as typed until Found hosts is used.
        val nextStatus = if (live.isEmpty()) {
            discoveryAttempts++
            if (discoveryAttempts <= 8) {
                "Looking for a host…"
            } else {
                "No host found yet — check Wi‑Fi/VPN or enter an IP."
            }
        } else {
            discoveryAttempts = 0
            val current = _state.value.client.discoveryStatus
            if (current.startsWith("Looking") || current.startsWith("No host found")) {
                if (live.size == 1) "1 host found." else "${live.size} hosts found."
            } else {
                current
            }
        }
        if (_state.value.client.discoveryStatus != nextStatus) {
            updateClient { copy(discoveryStatus = nextStatus) }
        }
    }

    fun onControlPortChange(value: String) {
        val port = value.trim()
        prefs.edit().putString(KEY_CONTROL_PORT, port).apply()
        _state.update {
            it.copy(games = it.games.copy(recentGameIds = loadRecentGameIds(it.client.host, port)), settings = it.settings.copy(controlPort = port))
        }
    }

    fun onInputPortChange(value: String) {
        val port = value.trim()
        updateSettings { copy(inputPort = port) }
        prefs.edit().putString(KEY_INPUT_PORT, port).apply()
    }

    fun onRemoteSshHostChange(value: String) {
        updateRemote { copy(sshHost = value) }
        prefs.edit().putString(KEY_REMOTE_SSH_HOST, value.trim()).apply()
    }

    fun onRemoteSshUserChange(value: String) {
        updateRemote { copy(sshUser = value) }
        prefs.edit().putString(KEY_REMOTE_SSH_USER, value.trim()).apply()
    }

    fun onRemoteSshPasswordChange(value: String) {
        updateRemote { copy(sshPassword = value) }
    }

    fun onRemoteSshPortChange(value: String) {
        updateRemote { copy(sshPort = value) }
        prefs.edit().putString(KEY_REMOTE_SSH_PORT, value.trim()).apply()
    }

    fun onRemoteDirectoryChange(value: String) {
        updateRemote { copy(directory = value) }
        prefs.edit().putString(KEY_REMOTE_DIRECTORY, value.trim()).apply()
    }

    fun onRemoteRomRootChange(value: String) {
        updateRemote { copy(romRoot = value) }
        prefs.edit().putString(KEY_REMOTE_ROM_ROOT, value.trim()).apply()
    }

    fun onRemoteHostConfigChange(value: String) {
        updateRemote { copy(hostConfig = value) }
        prefs.edit().putString(KEY_REMOTE_HOST_CONFIG, normalizeRemoteHostConfig(value)).apply()
    }

    fun onRemoteBinaryChange(value: String) {
        updateRemote { copy(binary = value) }
        prefs.edit().putString(KEY_REMOTE_BINARY, value.trim()).apply()
    }

    fun onRemoteStartScriptChange(value: String) {
        updateRemote { copy(startScript = value) }
        prefs.edit().putString(KEY_REMOTE_START_SCRIPT, value.trim()).apply()
    }

    fun onRemoteGpuChange(value: String) {
        updateRemote { copy(gpu = value) }
        prefs.edit().putString(KEY_REMOTE_GPU, value.trim()).apply()
    }

    fun onRemoteExtraArgsChange(value: String) {
        updateRemote { copy(extraArgs = value) }
        prefs.edit().putString(KEY_REMOTE_EXTRA_ARGS, value.trim()).apply()
    }

    fun onRemoteBaseControlPortChange(value: String) {
        updateRemote { copy(baseControlPort = value) }
        prefs.edit().putString(KEY_REMOTE_BASE_CONTROL, value.trim()).apply()
    }

    fun onRemoteBaseInputPortChange(value: String) {
        updateRemote { copy(baseInputPort = value) }
        prefs.edit().putString(KEY_REMOTE_BASE_INPUT, value.trim()).apply()
    }

    private fun setRemoteStatus(status: String, busy: Boolean? = null) {
        ClientFileLog.append("[remote] $status")
        if (busy == null) {
            updateRemote { copy(status = status) }
        } else {
            updateRemote { copy(busy = busy, status = status) }
        }
    }

    private fun startupSelectedGpu(output: String): String =
        output.lineSequence()
            .map { it.trim() }
            .firstNotNullOfOrNull { line ->
                if (!line.contains("[archstreamer-startup]") ||
                    !line.contains("gpu-role=encode") ||
                    line.contains("gpu-match=none")
                ) {
                    return@firstNotNullOfOrNull null
                }
                val marker = " selected="
                val start = line.indexOf(marker)
                if (start < 0) {
                    return@firstNotNullOfOrNull null
                }
                line.substring(start + marker.length)
                    .substringBefore(' ')
                    .trim()
                    .ifEmpty { null }
            }.orEmpty()

    fun ensureRemoteHost() {
        val snap = _state.value
        if (snap.remote.busy) return
        val host = snap.remote.sshHost.trim()
        val user = snap.remote.sshUser.trim()
        val password = snap.remote.sshPassword
        val directory = snap.remote.directory.trim()
        val storedHostConfig = normalizeRemoteHostConfig(snap.remote.hostConfig)
        val hostConfig = storedHostConfig.ifBlank { defaultRemoteGuiSettingsPath(user) }
        val binary = snap.remote.binary.trim().ifBlank { "host_runner" }
        val wantGpu = snap.remote.gpu.trim()
        val extraArgs = snap.remote.extraArgs.trim()
        val sshPort = snap.remote.sshPort.trim().toIntOrNull() ?: RemoteHost.DEFAULT_SSH_PORT
        val baseControl = snap.remote.baseControlPort.trim().toIntOrNull()
            ?: Protocol.DEFAULT_CONTROL_PORT
        val baseInput = snap.remote.baseInputPort.trim().toIntOrNull()
            ?: Protocol.DEFAULT_INPUT_PORT

        // Fields already persist on each change; flush again so a failed Ensure still keeps them.
        prefs.edit()
            .putString(KEY_REMOTE_SSH_HOST, host)
            .putString(KEY_REMOTE_SSH_USER, user)
            .putString(KEY_REMOTE_SSH_PORT, snap.remote.sshPort.trim().ifBlank { "22" })
            .putString(KEY_REMOTE_DIRECTORY, directory)
            .putString(KEY_REMOTE_HOST_CONFIG, storedHostConfig)
            .putString(KEY_REMOTE_BINARY, binary)
            .putString(KEY_REMOTE_GPU, wantGpu)
            .putString(KEY_REMOTE_EXTRA_ARGS, extraArgs)
            .putString(KEY_REMOTE_BASE_CONTROL, baseControl.toString())
            .putString(KEY_REMOTE_BASE_INPUT, baseInput.toString())
            .apply()

        if (host.isEmpty() || user.isEmpty()) {
            setRemoteStatus("SSH host and user are required.")
            return
        }
        if (password.isEmpty()) {
            setRemoteStatus("Enter the SSH password (it is not saved).")
            return
        }

        if (wantGpu.isEmpty()) {
            setRemoteStatus("Probing $host:$baseControl…", busy = true)
        } else {
            setRemoteStatus("Probing $host for a free lobby on GPU “$wantGpu”…", busy = true)
        }

        viewModelScope.launch(Dispatchers.IO) {
            fun applyPorts(control: Int, input: Int, status: String) {
                prefs.edit()
                    .putString(KEY_HOST, host)
                    .putString(KEY_CONTROL_PORT, control.toString())
                    .putString(KEY_INPUT_PORT, input.toString())
                    .putInt(KEY_REMOTE_TRACKED_CONTROL, control)
                    .apply()
                ClientFileLog.append("[remote] $status")
                _state.update {
                    it.copy(client = it.client.copy(host = host), remote = it.remote.copy(busy = false, status = status, trackedControlPort = control), games = it.games.copy(recentGameIds = loadRecentGameIds(host, control.toString())), settings = it.settings.copy(controlPort = control.toString(), inputPort = input.toString()))
                }
                refreshRemoteUsers()
            }

            fun fail(status: String) {
                setRemoteStatus(status, busy = false)
            }

            ClientFileLog.append(
                "[remote] ensure host=$host user=$user executable=$binary " +
                    "config=${hostConfig.ifEmpty { "(default)" }} ports=$baseControl/$baseInput " +
                    "gpu=${wantGpu.ifEmpty { "(default)" }}",
            )

            val resolvedGpuId = wantGpu
            val resolvedGpuLabel = wantGpu

            suspend fun queryProcessGpu(controlPort: Int): String {
                if (resolvedGpuId.isEmpty()) return ""
                val cmd = RemoteHost.encodeGpuQueryShell(controlPort)
                val ssh = RemoteHost.runSshCommand(host, sshPort, user, password, cmd, timeoutSec = 15)
                if (!ssh.ok) return ""
                return ssh.output.trim()
            }

            suspend fun startInstance(instanceIndex: Int, ports: RemoteHostPortBlock): Boolean {
                val cmd = RemoteHost.startShell(
                    binary,
                    hostConfig,
                    ports,
                    encodeGpu = resolvedGpuId,
                    extraArgs = extraArgs,
                )
                var msg = "SSH-starting remote executable (instance $instanceIndex, port ${ports.controlPort})"
                if (resolvedGpuLabel.isNotEmpty()) {
                    msg += " ($resolvedGpuLabel)"
                }
                msg += "…"
                setRemoteStatus(msg)
                var commandSummary =
                    "[remote] ssh start: executable=$binary config=${hostConfig.ifEmpty { "(none)" }} " +
                        "ports=${ports.controlPort}/${ports.inputPort}/${ports.videoPort}/${ports.audioPort} " +
                        "display=:${ports.virtualDisplay} gpu=${wantGpu.ifEmpty { "(default)" }}"
                if (extraArgs.isNotEmpty()) {
                    commandSummary += " args=$extraArgs"
                }
                ClientFileLog.append(commandSummary)
                val ssh = RemoteHost.runSshCommand(host, sshPort, user, password, cmd)
                if (!ssh.ok) {
                    fail("SSH start failed: ${ssh.error}")
                    return false
                }
                if (ssh.output.isNotBlank()) {
                    ClientFileLog.append("[remote] ssh stdout: ${ssh.output}")
                    val selectedGpu = startupSelectedGpu(ssh.output)
                    if (wantGpu.isNotEmpty() && selectedGpu.isNotEmpty() && selectedGpu != wantGpu) {
                        prefs.edit().putString(KEY_REMOTE_GPU, selectedGpu).apply()
                        updateRemote { copy(gpu = selectedGpu) }
                        ClientFileLog.append("[remote] updated GPU override to $selectedGpu from startup match")
                    }
                }
                repeat(20) {
                    delay(500)
                    if (RemoteHost.probeActiveSession(host, ports.controlPort) != null) {
                        val gpuNote = if (resolvedGpuLabel.isNotEmpty()) " $resolvedGpuLabel" else ""
                        applyPorts(
                            ports.controlPort,
                            ports.inputPort,
                            "Started new host instance on $host:${ports.controlPort}$gpuNote",
                        )
                        return true
                    }
                }
                fail("SSH start reported success but control port ${ports.controlPort} never answered")
                return false
            }

            for (n in 0..8) {
                val ports = RemoteHost.portBlock(n, baseControl, baseInput)
                    val info = RemoteHost.probeActiveSession(host, ports.controlPort)
                    if (info != null) {
                        val processGpu = queryProcessGpu(ports.controlPort)
                    if (RemoteHost.lobbyUsableForGpu(info, resolvedGpuId, processGpu, emptyList())) {
                        val slotText = if (info.activeSlots != null && info.maxSlots != null) {
                            " (slots ${info.activeSlots}/${info.maxSlots})"
                        } else {
                            ""
                        }
                        val gpuText = if (resolvedGpuLabel.isNotEmpty()) " $resolvedGpuLabel" else ""
                        applyPorts(
                            ports.controlPort,
                            ports.inputPort,
                            "Reusing existing host instance on $host:${ports.controlPort}$slotText$gpuText",
                        )
                        return@launch
                    }
                    continue
                }
                if (n == 0) {
                    setRemoteStatus("No host on base port — will SSH-start…")
                }
                startInstance(n, ports)
                return@launch
            }

            fail(
                if (wantGpu.isEmpty()) {
                    "All probed host instances are full."
                } else {
                    val label = resolvedGpuLabel.ifEmpty { wantGpu }
                    "No free lobby on GPU “$label” (existing instances full or different GPU)."
                },
            )
        }
    }

    fun stopRemoteHost() {
        val snap = _state.value
        if (snap.remote.busy) return
        val host = snap.remote.sshHost.trim()
        val user = snap.remote.sshUser.trim()
        val password = snap.remote.sshPassword
        val wantGpu = snap.remote.gpu.trim()
        val sshPort = snap.remote.sshPort.trim().toIntOrNull() ?: RemoteHost.DEFAULT_SSH_PORT
        val baseControl = snap.remote.baseControlPort.trim().toIntOrNull()
            ?: Protocol.DEFAULT_CONTROL_PORT
        val baseInput = snap.remote.baseInputPort.trim().toIntOrNull()
            ?: Protocol.DEFAULT_INPUT_PORT
        var control = if (snap.remote.trackedControlPort > 0) {
            snap.remote.trackedControlPort
        } else {
            baseControl
        }

        if (host.isEmpty() || user.isEmpty()) {
            setRemoteStatus("SSH host and user are required to stop.")
            return
        }
        if (password.isEmpty()) {
            setRemoteStatus("Enter the SSH password (it is not saved).")
            return
        }

        if (snap.remote.trackedControlPort > 0 || wantGpu.isEmpty()) {
            setRemoteStatus("Stopping remote host on control port $control…", busy = true)
        } else {
            setRemoteStatus("Finding remote host for GPU “$wantGpu” to stop…", busy = true)
        }

        viewModelScope.launch(Dispatchers.IO) {
            var resolvedLabel = ""
            if (snap.remote.trackedControlPort <= 0 && wantGpu.isNotEmpty()) {
                resolvedLabel = wantGpu
                var foundPort: Int? = null
                for (n in 0 until 8) {
                    val ports = RemoteHost.portBlock(n, baseControl, baseInput)
                    val gpuSsh = RemoteHost.runSshCommand(
                        host,
                        sshPort,
                        user,
                        password,
                        RemoteHost.encodeGpuQueryShell(ports.controlPort),
                        timeoutSec = 15,
                    )
                    if (!gpuSsh.ok) continue
                    val processGpu = gpuSsh.output.trim()
                    if (RemoteHost.gpuPreferenceMatches(wantGpu, processGpu)) {
                        foundPort = ports.controlPort
                        break
                    }
                }
                if (foundPort == null) {
                    setRemoteStatus("No running host_runner found for $resolvedLabel.", busy = false)
                    return@launch
                }
                control = foundPort
                setRemoteStatus("Stopping $resolvedLabel on control port $control…")
            }

            val cmd = RemoteHost.stopShell(control)
            ClientFileLog.append("[remote] ssh stop cmd: $cmd")
            val ssh = RemoteHost.runSshCommand(host, sshPort, user, password, cmd)
            if (ssh.ok) {
                var msg = "Stopped remote host on control port $control."
                if (resolvedLabel.isNotEmpty()) msg += " ($resolvedLabel)"
                updateRemote { copy(busy = false, status = msg, trackedControlPort = 0, users = emptyList(), selectedUserIndex = -1) }
            } else {
                setRemoteStatus("SSH stop failed: ${ssh.error}", busy = false)
            }
        }
    }

    fun selectRemoteUser(index: Int) {
        updateRemote { copy(selectedUserIndex = index) }
    }

    fun refreshRemoteUsers() {
        val snap = _state.value
        if (snap.remote.busy) {
            setRemoteStatus("Remote action already running.")
            return
        }
        val host = snap.remote.sshHost.trim()
        val user = snap.remote.sshUser.trim()
        val password = snap.remote.sshPassword
        val sshPort = snap.remote.sshPort.trim().toIntOrNull() ?: RemoteHost.DEFAULT_SSH_PORT
        if (host.isEmpty() || user.isEmpty()) {
            setRemoteStatus("SSH host and user are required.")
            return
        }
        if (password.isEmpty()) {
            setRemoteStatus("Enter the SSH password (it is not saved).")
            return
        }
        setRemoteStatus("Refreshing remote users…", busy = true)
        viewModelScope.launch(Dispatchers.IO) {
            val cmd = RemoteHost.listPresenceShell()
            val ssh = RemoteHost.runSshCommand(host, sshPort, user, password, cmd)
            if (!ssh.ok) {
                setRemoteStatus("Refresh users failed: ${ssh.error}", busy = false)
                return@launch
            }
            val parsed = RemoteHost.parsePresenceOutput(ssh.output)
            val actives = parsed.filter { it.kind == "active" }
            val connected = parsed.filter { it.kind == "connected" }.filter { row ->
                actives.none { active ->
                    active.slotIndex == row.slotIndex &&
                        active.username == row.username &&
                        row.seated
                }
            }
            val rows = actives + connected
            // Keep pointing at the same person across a refresh — Kick refreshes right after
            // it fires, and resetting here left the highlight (and so Kick) unusable.
            val was = snap.remote.users.getOrNull(snap.remote.selectedUserIndex)
            val keep = rows.indexOfFirst {
                was != null &&
                    it.kind == was.kind &&
                    it.clientId == was.clientId &&
                    it.slotIndex == was.slotIndex &&
                    it.username == was.username
            }
            updateRemote { copy(busy = false, users = rows, selectedUserIndex = keep, status = "Remote users: ${rows.size} row(s).") }
        }
    }

    fun kickRemoteUser() {
        val snap = _state.value
        if (snap.remote.busy) {
            setRemoteStatus("Remote action already running.")
            return
        }
        val index = snap.remote.selectedUserIndex
        val row = snap.remote.users.getOrNull(index)
        if (row == null) {
            setRemoteStatus("Select a remote user row first.")
            return
        }
        val host = snap.remote.sshHost.trim()
        val user = snap.remote.sshUser.trim()
        val password = snap.remote.sshPassword
        val sshPort = snap.remote.sshPort.trim().toIntOrNull() ?: RemoteHost.DEFAULT_SSH_PORT
        if (host.isEmpty() || user.isEmpty()) {
            setRemoteStatus("SSH host and user are required.")
            return
        }
        if (password.isEmpty()) {
            setRemoteStatus("Enter the SSH password (it is not saved).")
            return
        }
        val label = row.label()
        setRemoteStatus("Kicking $label…", busy = true)
        viewModelScope.launch(Dispatchers.IO) {
            val cmd = if (row.kind == "active") {
                RemoteHost.kickActiveShell(row.slotIndex)
            } else {
                RemoteHost.kickConnectedShell(row.clientId, row.slotIndex)
            }
            val ssh = RemoteHost.runSshCommand(host, sshPort, user, password, cmd)
            if (!ssh.ok) {
                setRemoteStatus("Kick failed: ${ssh.error}", busy = false)
                return@launch
            }
            setRemoteStatus("Kick requested for $label.", busy = false)
            refreshRemoteUsers()
        }
    }

    fun onUsernameChange(value: String) {
        val username = value.trim().let { raw ->
            if (raw.equals(PLACEHOLDER_USERNAME, ignoreCase = true)) "" else raw
        }
        // Only persist real profile names. Clearing the field must not erase SharedPreferences —
        // Connect/disconnect/restart used to wipe merk by writing "" (or inventing "android").
        if (isProfileUsername(username)) {
            prefs.edit().putString(KEY_USERNAME, username).apply()
        }
        _state.update {
            it.copy(games = it.games.copy(recentGameIds = loadRecentGameIds(it.client.host, it.settings.controlPort)), profile = it.profile.copy(username = username, hasProfileUsername = isProfileUsername(username) || profileUsernameOrNull() != null))
        }
        reloadControlsFromLocalStore()
        refreshControlsSyncReady()
    }

    /** Re-fill Profile from SharedPreferences if the UI field was cleared without a new name. */
    private fun rehydrateUsernameFromPrefs() {
        if (isProfileUsername(_state.value.profile.username.trim())) return
        val stored = profileUsernameOrNull() ?: return
        updateProfile { copy(username = stored, hasProfileUsername = true) }
    }

    /** Saved profile name for host sessions — never the "android" placeholder. */
    private fun sessionUsernameOrNull(): String? {
        rehydrateUsernameFromPrefs()
        val fromState = _state.value.profile.username.trim()
        if (isProfileUsername(fromState)) {
            return fromState
        }
        return profileUsernameOrNull()
    }

    fun pullControlsFromHost() {
        viewModelScope.launch(Dispatchers.IO) {
            _state.update { it.copy(busy = true, status = "Pulling controls…") }
            runCatching {
                val username = requireProfileUsername()
                withControlsSyncConnection { send, receive ->
                    // Reached only on an authenticated connection, so the name is a profile.
                    confirmProfileUsername(username)
                    ClientFileLog.conn("controls pull request user=$username")
                    send(PacketCodec.controlsDbPull(username))
                    when (val packet = receive()) {
                        is IncomingPacket.ControlsDb -> {
                            ClientFileLog.conn(
                                "controls pull response user=$username found=${packet.found} bytes=${packet.dbBytes.size}",
                            )
                            if (!packet.found || packet.dbBytes.isEmpty()) {
                                error("No controls stored on host for $username")
                            }
                            if (!cadenceControls.importPackBytes(username, packet.dbBytes)) {
                                error("Failed to import controls database")
                            }
                            reloadControlsFromLocalStore()
                            ClientFileLog.conn("controls pull imported user=$username")
                            "Pulled controls for $username"
                        }
                        is IncomingPacket.Error -> error(packet.value.message)
                        else -> error("unexpected response: $packet")
                    }
                }
            }.fold(
                onSuccess = { msg ->
                    _state.update { it.copy(busy = false, status = msg) }
                },
                onFailure = { err ->
                    _state.update {
                        it.copy(busy = false, status = "Pull failed: ${err.message}")
                    }
                },
            )
        }
    }

    fun pushControlsToHost() {
        viewModelScope.launch(Dispatchers.IO) {
            _state.update { it.copy(busy = true, status = "Pushing controls…") }
            runCatching {
                val username = requireProfileUsername()
                withControlsSyncConnection { send, receive ->
                    confirmProfileUsername(username)
                    persistOverlayProfiles()
                    persistButtonMapDocument()
                    val bytes = cadenceControls.exportPackBytes(username)
                    ClientFileLog.conn("controls push request user=$username bytes=${bytes.size}")
                    send(PacketCodec.controlsDbPush(username, bytes))
                    when (val packet = receive()) {
                        is IncomingPacket.ControlsDbAck -> {
                            ClientFileLog.conn(
                                "controls push ack user=$username ok=${packet.ok} message=${packet.message}",
                            )
                            if (!packet.ok) error(packet.message.ifBlank { "push rejected" })
                            "Pushed controls for $username"
                        }
                        is IncomingPacket.Error -> error(packet.value.message)
                        else -> error("unexpected response: $packet")
                    }
                }
            }.fold(
                onSuccess = { msg ->
                    _state.update { it.copy(busy = false, status = msg) }
                },
                onFailure = { err ->
                    _state.update {
                        it.copy(busy = false, status = "Push failed: ${err.message}")
                    }
                },
            )
        }
    }

    /**
     * Sync only on an already-authenticated connection (LobbyPresence or live session).
     * Does not dial a temporary socket.
     */
    private suspend fun <T> withControlsSyncConnection(
        block: suspend (
            send: (ByteArray) -> Unit,
            receive: suspend () -> IncomingPacket,
        ) -> T,
    ): T {
        val held = lobbyPresence
        if (held != null && held.isConnected()) {
            return block(
                { bytes -> held.send(bytes) },
                { held.receive() },
            )
        }
        val active = session
        if (active != null && _state.value.playing) {
            val deferred = CompletableDeferred<IncomingPacket>()
            check(controlsSyncWaiter.compareAndSet(null, deferred)) {
                "controls sync already in progress"
            }
            try {
                return block(
                    { bytes -> active.sendControlPacket(bytes) },
                    { deferred.await() },
                )
            } finally {
                controlsSyncWaiter.compareAndSet(deferred, null)
            }
        }
        error("Connect to a host (with password) before syncing controls")
    }

    fun onPasswordChange(value: String) {
        updateClient { copy(password = value) }
    }

    fun onNewPasswordChange(value: String) {
        updateProfile { copy(newPassword = value) }
    }

    fun onConfirmPasswordChange(value: String) {
        updateProfile { copy(confirmPassword = value) }
    }

    fun onChangeCurrentPasswordChange(value: String) {
        updateProfile { copy(changeCurrentPassword = value) }
    }

    fun onForcePasswordDraftChange(value: String) {
        updateProfile { copy(forcePasswordDraft = value) }
    }

    fun onForcePasswordConfirmChange(value: String) {
        updateProfile { copy(forcePasswordConfirm = value) }
    }

    fun submitForcePasswordChange() {
        val snap = _state.value
        val first = snap.profile.forcePasswordDraft
        val second = snap.profile.forcePasswordConfirm
        if (first.isEmpty() || first != second) {
            updateProfile { copy(passwordStatus = "New passwords must match and not be empty.") }
            return
        }
        passwordChangeResult = first
        passwordChangeLatch?.countDown()
        _state.update {
            it.copy(client = it.client.copy(password = first), profile = it.profile.copy(forcePasswordChange = false, forcePasswordDraft = "", forcePasswordConfirm = "", passwordStatus = ""))
        }
    }

    fun cancelForcePasswordChange() {
        passwordChangeResult = ""
        passwordChangeLatch?.countDown()
        updateProfile { copy(forcePasswordChange = false, forcePasswordDraft = "", forcePasswordConfirm = "") }
    }

    fun changePasswordOnHost() {
        if (_state.value.busy) return
        val host = _state.value.client.route.primary
        if (host.isEmpty()) {
            updateProfile { copy(passwordStatus = "Set a Host IP on the Client tab first.") }
            return
        }
        val controlPort = _state.value.settings.controlPort.toIntOrNull() ?: Protocol.DEFAULT_CONTROL_PORT
        val username = sessionUsernameOrNull()
        if (username == null) {
            _state.update {
                it.copy(section = NavSection.Profile, profile = it.profile.copy(passwordStatus = "Set a Profile username before changing password."))
            }
            return
        }
        val current = _state.value.client.password.ifEmpty { _state.value.profile.changeCurrentPassword }
        val newPw = _state.value.profile.newPassword
        val confirm = _state.value.profile.confirmPassword
        if (current.isEmpty()) {
            updateProfile { copy(passwordStatus = "Enter your password on the Client tab, or Current password here.") }
            return
        }
        if (newPw.isEmpty() || newPw != confirm) {
            updateProfile { copy(passwordStatus = "New passwords must match and not be empty.") }
            return
        }
        _state.update { it.copy(busy = true, profile = it.profile.copy(passwordStatus = "Changing password…")) }
        viewModelScope.launch {
            val result = withContext(Dispatchers.IO) {
                runCatching {
                    ControlConnection(host, controlPort).use { conn ->
                        conn.connect()
                        conn.send(PacketCodec.passwordChange(username, current, newPw))
                        when (val reply = conn.receive()) {
                            is IncomingPacket.Error -> reply.value.message
                            else -> "unexpected reply from host"
                        }
                    }
                }
            }
            result.fold(
                onSuccess = { message ->
                    _state.update {
                        it.copy(busy = false, client = it.client.copy(password = if (message == "password updated") newPw else it.client.password), profile = it.profile.copy(passwordStatus = message, changeCurrentPassword = if (message == "password updated") "" else it.profile.changeCurrentPassword, newPassword = if (message == "password updated") "" else it.profile.newPassword, confirmPassword = if (message == "password updated") "" else it.profile.confirmPassword))
                    }
                },
                onFailure = { error ->
                    _state.update {
                        it.copy(busy = false, profile = it.profile.copy(passwordStatus = "Change password failed: ${error.message}"))
                    }
                },
            )
        }
    }

    fun onLogSessionsChange(value: String) {
        val sessions = value.trim().filter { it.isDigit() }.ifBlank { "3" }
        updateSettings { copy(logSessions = sessions) }
        prefs.edit().putString(KEY_LOG_SESSIONS, sessions).apply()
    }

    fun setLogControls(enabled: Boolean) {
        updateSettings { copy(logControls = enabled) }
        prefs.edit().putBoolean(KEY_LOG_CONTROLS, enabled).apply()
        lastLoggedSourcePad = null
        ClientFileLog.append(
            if (enabled) "ctrl: logging enabled" else "ctrl: logging disabled",
        )
    }

    fun setLogConnections(enabled: Boolean) {
        updateSettings { copy(logConnections = enabled) }
        prefs.edit().putBoolean(KEY_LOG_CONNECTIONS, enabled).apply()
        ClientFileLog.logConnections = enabled
        ClientFileLog.append(
            if (enabled) "conn: logging enabled" else "conn: logging disabled",
        )
    }

    /** Append a controls-debug line when Settings → Debug → Log controls is on. */
    private fun logControl(message: String) {
        if (!_state.value.settings.logControls) return
        ClientFileLog.append("ctrl: $message")
    }

    private fun formatPad(pad: ControllerState): String =
        "buttons=0x${pad.buttons.toString(16)}" +
            " sticks=${pad.leftX},${pad.leftY}/${pad.rightX},${pad.rightY}" +
            " triggers=${pad.leftTrigger}/${pad.rightTrigger}"

    private fun logControlPad(source: String, pad: ControllerState, extra: String = "") {
        if (!_state.value.settings.logControls) return
        val prev = lastLoggedSourcePad
        if (prev != null && pad.sameControlsAs(prev)) return
        lastLoggedSourcePad = pad
        val suffix = if (extra.isEmpty()) "" else " $extra"
        ClientFileLog.append("ctrl: $source → ${formatPad(pad)}$suffix")
    }

    fun sendLogsToHost() {
        if (_state.value.busy) return
        val snap = _state.value
        val route = snap.client.route
        if (route.primary.isEmpty()) {
            updateSettings { copy(logSendStatus = "Set a Host IP on the Client tab first.") }
            return
        }
        route.problem()?.let { problem ->
            updateSettings { copy(logSendStatus = problem) }
            return
        }
        val controlPort = snap.settings.controlPort.toIntOrNull() ?: Protocol.DEFAULT_CONTROL_PORT
        val sessions = (snap.settings.logSessions.toIntOrNull() ?: 3).coerceIn(1, 20)
        val username = sessionUsernameOrNull() ?: "android-client"
        _state.update { it.copy(busy = true, settings = it.settings.copy(logSendStatus = "Sending logs…")) }
        ClientFileLog.append("Send logs requested ($sessions session(s)) → ${route.primary}:$controlPort")
        viewModelScope.launch {
            val result = withContext(Dispatchers.IO) {
                runCatching {
                    val text = ClientFileLog.extractLastSessions(sessions)
                    require(text.isNotEmpty()) { "client log is empty" }
                    hostConnection.reachAsIs(route, controlPort, purpose = "send logs") { host ->
                        ControlConnection(host, controlPort).use { conn ->
                            conn.connect()
                            conn.send(PacketCodec.clientLogBundle(username, sessions, text))
                            when (val reply = conn.receive()) {
                                is IncomingPacket.Error -> reply.value.message
                                else -> "unexpected reply from host"
                            }
                        }
                    }.value
                }
            }
            result.fold(
                onSuccess = { message ->
                    ClientFileLog.append("Send logs ok: $message")
                    _state.update {
                        it.copy(busy = false, status = message, settings = it.settings.copy(logSendStatus = message))
                    }
                },
                onFailure = { error ->
                    val msg = "Send logs failed: ${error.message}"
                    ClientFileLog.append(msg)
                    _state.update {
                        it.copy(busy = false, status = msg, settings = it.settings.copy(logSendStatus = msg))
                    }
                },
            )
        }
    }

    fun clearClientLogs() {
        if (_state.value.busy) return
        _state.update {
            it.copy(
                busy = true,
                settings = it.settings.copy(logSendStatus = "Clearing logs…"),
            )
        }
        viewModelScope.launch {
            val result = withContext(Dispatchers.IO) {
                runCatching { ClientFileLog.clear() }
            }
            result.fold(
                onSuccess = { previousSize ->
                    val mb = previousSize.toDouble() / (1024.0 * 1024.0)
                    val message = if (previousSize >= 1024 * 1024) {
                        "Logs cleared (${String.format("%.1f", mb)} MB removed)."
                    } else {
                        "Logs cleared ($previousSize bytes removed)."
                    }
                    _state.update {
                        it.copy(
                            busy = false,
                            status = message,
                            settings = it.settings.copy(logSendStatus = message),
                        )
                    }
                },
                onFailure = { error ->
                    val message = "Clear logs failed: ${error.message}"
                    ClientFileLog.append(message)
                    _state.update {
                        it.copy(
                            busy = false,
                            status = message,
                            settings = it.settings.copy(logSendStatus = message),
                        )
                    }
                },
            )
        }
    }

    fun onFilterChange(value: String) {
        val filter = value.trim().lowercase()
        updateGames {
            val expanded = if (filter.isEmpty()) {
                expandedSystems
            } else {
                // Auto-expand systems (and Recents) that still have matches under the filter.
                val matched = items.filter {
                    it.title().lowercase().contains(filter) ||
                        it.version.lowercase().contains(filter) ||
                        it.systemName.lowercase().contains(filter) ||
                        it.systemKey.lowercase().contains(filter)
                }
                val systems = matched
                    .map { it.systemName.ifBlank { it.systemKey.ifBlank { "Other" } } }
                    .toMutableSet()
                val recentHit = recentGameIds.any { id ->
                    matched.any { it.id == id }
                }
                if (recentHit) {
                    systems.add(RECENT_GROUP)
                }
                systems
            }
            copy(filter = value, expandedSystems = expanded)
        }
    }

    fun toggleSystemExpanded(systemName: String) {
        updateGames {
            val next = expandedSystems.toMutableSet()
            if (!next.add(systemName)) next.remove(systemName)
            copy(expandedSystems = next)
        }
    }

    fun setReceiveVideo(value: Boolean) = updateStream { copy(receiveVideo = value) }

    fun setReceiveAudio(value: Boolean) {
        updateStream { copy(receiveAudio = value) }
        val active = session
        if (active != null) {
            viewModelScope.launch(Dispatchers.IO) {
                runCatching { active.setReceiveAudio(value) }
                    .onFailure { err ->
                        ClientFileLog.conn("receive audio toggle failed: ${err.message ?: err}")
                    }
                _state.update {
                    it.copy(status = if (value) "Audio on." else "Audio muted.")
                }
            }
        }
    }

    fun setStreamQuality(tier: MediaQualityTier) {
        updateStream { copy(quality = tier) }
        prefs.edit().putInt(KEY_STREAM_QUALITY, tier.id).apply()
    }

    fun setStreamBitrate(bitrate: MediaStreamBitrate) {
        updateStream { copy(bitrate = bitrate) }
        prefs.edit().putInt(KEY_STREAM_BITRATE, bitrate.id).apply()
    }

    fun setStreamSize(size: MediaStreamSize) {
        updateStream { copy(size = size) }
        prefs.edit().putInt(KEY_STREAM_SIZE, size.id).apply()
    }

    fun setStreamFeel(feel: MediaStreamFeel) {
        updateStream { copy(feel = feel) }
        prefs.edit().putInt(KEY_STREAM_FEEL, feel.id).apply()
    }

    fun showPairReceiveQr() {
        pairListenSession?.close()
        pairListenSession = null
        _state.update {
            it.copy(pairing = it.pairing.copy(receiveQr = null, status = "Preparing QR receiver..."))
        }
        pairRelayJob?.cancel()
        pairRelayJob = null
        val relayHost = _state.value.client.route.primary
        val relayPort = _state.value.settings.controlPort.toIntOrNull() ?: Protocol.DEFAULT_CONTROL_PORT
        viewModelScope.launch(Dispatchers.IO) {
            runCatching {
                PairServer.start(
                    relayHost = relayHost,
                    relayPort = relayPort,
                    onProfile = { profile ->
                        viewModelScope.launch {
                            applyPairProfile(profile)
                            closePairReceiveQr("Forms imported from paired device.")
                        }
                    },
                    onError = { message ->
                        viewModelScope.launch {
                            _state.update {
                                it.copy(pairing = it.pairing.copy(status = "Pair receive failed: $message"))
                            }
                        }
                    },
                )
            }.onSuccess { listen ->
                val qr = PairQr.encode(listen.uri)
                pairListenSession = listen
                startPairRelayPoll(listen.token, relayHost, relayPort)
                _state.update {
                    it.copy(
                        pairing = it.pairing.copy(
                            receiveQr = qr,
                            status = "Scan this QR from the device that has the forms.",
                        ),
                    )
                }
            }.onFailure { error ->
                _state.update {
                    it.copy(
                        pairing = it.pairing.copy(
                            receiveQr = null,
                            status = "Pair receive unavailable: ${error.message ?: error}",
                        ),
                    )
                }
            }
        }
    }

    fun closePairReceiveQr(status: String = "") {
        pairListenSession?.close()
        pairListenSession = null
        pairRelayJob?.cancel()
        pairRelayJob = null
        _state.update {
            it.copy(pairing = it.pairing.copy(receiveQr = null, status = status))
        }
    }

    fun requestPairQrScan() {
        _activityEffects.tryEmit(ClientActivityEffect.LaunchPairQrScanner)
    }

    fun onPairScanResult(raw: String?) {
        if (raw.isNullOrBlank()) {
            _state.update { it.copy(pairing = it.pairing.copy(status = "QR scan cancelled.")) }
            return
        }
        val target = runCatching { PairTarget.parseUri(raw) }
            .getOrElse { error ->
                _state.update {
                    it.copy(pairing = it.pairing.copy(status = "Pair send failed: ${error.message ?: error}"))
                }
                return
            }
        val profile = currentPairProfile()
        _state.update { it.copy(pairing = it.pairing.copy(status = "Sending forms...")) }
        viewModelScope.launch(Dispatchers.IO) {
            runCatching {
                try {
                    PairClient.push(target, profile)
                    "Forms sent directly to paired device."
                } catch (direct: Throwable) {
                    ClientFileLog.conn("pair direct send failed: ${direct.message ?: direct}; trying host relay")
                    pushPairFormsViaRelay(target, profile)
                }
            }.onSuccess { message ->
                _state.update { state ->
                    state.copy(pairing = state.pairing.copy(status = message))
                }
            }.onFailure { error ->
                _state.update {
                    it.copy(
                        pairing = it.pairing.copy(
                            status = "Pair send failed: ${error.message ?: error}",
                        ),
                    )
                }
            }
        }
    }

    private fun startPairRelayPoll(token: String, relayHost: String, relayPort: Int) {
        if (relayHost.isBlank() || relayPort !in 1..65535) return
        pairRelayJob?.cancel()
        pairRelayJob = viewModelScope.launch(Dispatchers.IO) {
            while (isActive && pairListenSession != null) {
                delay(2_000)
                val response = runCatching {
                    pullPairFormsViaRelay(relayHost, relayPort, token)
                }.getOrNull()
                if (response == null || !response.found || response.profileJson.isEmpty()) {
                    continue
                }
                val profileResult = runCatching {
                    PairProfile.fromJson(response.profileJson.decodeToString())
                }
                if (profileResult.isFailure) {
                    val error = profileResult.exceptionOrNull()
                    _state.update { state ->
                        state.copy(pairing = state.pairing.copy(status = "Pair relay failed: ${error?.message ?: error}"))
                    }
                    continue
                }
                val profile = profileResult.getOrThrow()
                withContext(Dispatchers.Main) {
                    applyPairProfile(profile)
                    pairListenSession?.close()
                    pairListenSession = null
                    _state.update {
                        it.copy(
                            pairing = it.pairing.copy(
                                receiveQr = null,
                                status = "Forms imported through host relay.",
                            ),
                        )
                    }
                }
                break
            }
        }
    }

    private fun pushPairFormsViaRelay(target: PairTarget, profile: PairProfile): String {
        val relayHost = target.relayHost.ifBlank { _state.value.client.route.primary }
        val relayPort = if (target.relayPort in 1..65535) {
            target.relayPort
        } else {
            _state.value.settings.controlPort.toIntOrNull() ?: Protocol.DEFAULT_CONTROL_PORT
        }
        require(relayHost.isNotBlank()) { "direct send failed and QR has no relay host" }
        ControlConnection(relayHost, relayPort).use { conn ->
            conn.connect()
            conn.send(PacketCodec.pairFormRelayPush(target.token, profile.toJson().encodeToByteArray()))
            return when (val packet = conn.receive()) {
                is IncomingPacket.PairFormRelayAck -> {
                    if (!packet.ok) error(packet.message.ifBlank { "host relay rejected forms" })
                    "Direct send failed; forms handed to host relay."
                }
                is IncomingPacket.Error -> error(packet.value.message)
                else -> error("unexpected relay response: $packet")
            }
        }
    }

    private fun pullPairFormsViaRelay(
        relayHost: String,
        relayPort: Int,
        token: String,
    ): IncomingPacket.PairFormRelayResponse {
        ControlConnection(relayHost, relayPort).use { conn ->
            conn.connect(timeoutMs = 3_000)
            conn.send(PacketCodec.pairFormRelayPull(token))
            return when (val packet = conn.receive()) {
                is IncomingPacket.PairFormRelayResponse -> packet
                is IncomingPacket.Error -> IncomingPacket.PairFormRelayResponse(
                    found = false,
                    profileJson = ByteArray(0),
                    message = packet.value.message,
                )
                else -> IncomingPacket.PairFormRelayResponse(
                    found = false,
                    profileJson = ByteArray(0),
                    message = "unexpected relay response: $packet",
                )
            }
        }
    }

    private fun currentPairProfile(): PairProfile {
        val snap = _state.value
        return PairProfile(
            host = snap.client.host,
            altHost = snap.client.altHost,
            controlPort = snap.settings.controlPort,
            inputPort = snap.settings.inputPort,
            username = snap.profile.username,
            password = snap.client.password,
            streamQuality = snap.stream.quality.id,
            streamBitrate = snap.stream.bitrate.id,
            streamSize = snap.stream.size.id,
            streamFeel = snap.stream.feel.id,
            remoteSshHost = snap.remote.sshHost,
            remoteSshUser = snap.remote.sshUser,
            remoteSshPassword = snap.remote.sshPassword,
            remoteSshPort = snap.remote.sshPort,
            remoteDirectory = snap.remote.directory,
            remoteRomRoot = snap.remote.romRoot,
            remoteHostConfig = snap.remote.hostConfig,
            remoteBinary = snap.remote.binary,
            remoteStartScript = snap.remote.startScript,
            remoteGpu = snap.remote.gpu,
            remoteExtraArgs = snap.remote.extraArgs,
            remoteBaseControlPort = snap.remote.baseControlPort,
            remoteBaseInputPort = snap.remote.baseInputPort,
        )
    }

    private fun applyPairProfile(profile: PairProfile) {
        val host = profile.host.trim()
        val altHost = profile.altHost.trim()
        val controlPort = profile.controlPort.trim()
            .ifBlank { Protocol.DEFAULT_CONTROL_PORT.toString() }
        val inputPort = profile.inputPort.trim()
            .ifBlank { Protocol.DEFAULT_INPUT_PORT.toString() }
        val username = profile.username.trim()
        val remoteSshPort = profile.remoteSshPort.trim().ifBlank { "22" }
        val remoteBinary = profile.remoteBinary.trim().ifBlank { "host_runner" }
        val remoteBaseControl = profile.remoteBaseControlPort.trim()
            .ifBlank { Protocol.DEFAULT_CONTROL_PORT.toString() }
        val remoteBaseInput = profile.remoteBaseInputPort.trim()
            .ifBlank { Protocol.DEFAULT_INPUT_PORT.toString() }
        val quality = MediaQualityTier.entries.firstOrNull { it.id == profile.streamQuality }
            ?: MediaQualityTier.Medium
        val bitrate = MediaStreamBitrate.entries.firstOrNull { it.id == profile.streamBitrate }
            ?: MediaStreamBitrate.Kbps3500
        val size = MediaStreamSize.entries.firstOrNull { it.id == profile.streamSize }
            ?: MediaStreamSize.P540
        val feel = MediaStreamFeel.entries.firstOrNull { it.id == profile.streamFeel }
            ?: MediaStreamFeel.LowLatency

        prefs.edit()
            .putString(KEY_HOST, host)
            .putString(KEY_ALT_HOST, altHost)
            .putString(KEY_CONTROL_PORT, controlPort)
            .putString(KEY_INPUT_PORT, inputPort)
            .putString(KEY_USERNAME, username)
            .putInt(KEY_STREAM_QUALITY, quality.id)
            .putInt(KEY_STREAM_BITRATE, bitrate.id)
            .putInt(KEY_STREAM_SIZE, size.id)
            .putInt(KEY_STREAM_FEEL, feel.id)
            .putString(KEY_REMOTE_SSH_HOST, profile.remoteSshHost.trim())
            .putString(KEY_REMOTE_SSH_USER, profile.remoteSshUser.trim())
            .putString(KEY_REMOTE_SSH_PORT, remoteSshPort)
            .putString(KEY_REMOTE_DIRECTORY, profile.remoteDirectory.trim())
            .putString(KEY_REMOTE_ROM_ROOT, profile.remoteRomRoot.trim())
            .putString(KEY_REMOTE_HOST_CONFIG, profile.remoteHostConfig.trim())
            .putString(KEY_REMOTE_BINARY, remoteBinary)
            .putString(KEY_REMOTE_START_SCRIPT, profile.remoteStartScript.trim())
            .putString(KEY_REMOTE_GPU, profile.remoteGpu.trim())
            .putString(KEY_REMOTE_EXTRA_ARGS, profile.remoteExtraArgs.trim())
            .putString(KEY_REMOTE_BASE_CONTROL, remoteBaseControl)
            .putString(KEY_REMOTE_BASE_INPUT, remoteBaseInput)
            .apply()

        _state.update {
            it.copy(
                status = "Imported paired forms.",
                client = it.client.copy(
                    host = host,
                    altHost = altHost,
                    password = profile.password,
                    discoveryStatus = "",
                ),
                remote = it.remote.copy(
                    sshHost = profile.remoteSshHost.trim(),
                    sshUser = profile.remoteSshUser.trim(),
                    sshPassword = profile.remoteSshPassword,
                    sshPort = remoteSshPort,
                    directory = profile.remoteDirectory.trim(),
                    romRoot = profile.remoteRomRoot.trim(),
                    hostConfig = profile.remoteHostConfig.trim(),
                    binary = remoteBinary,
                    startScript = profile.remoteStartScript.trim(),
                    gpu = profile.remoteGpu.trim(),
                    extraArgs = profile.remoteExtraArgs.trim(),
                    baseControlPort = remoteBaseControl,
                    baseInputPort = remoteBaseInput,
                    status = "Imported paired Remote form.",
                ),
                games = it.games.copy(recentGameIds = loadRecentGameIds(host, controlPort)),
                stream = it.stream.copy(
                    quality = quality,
                    bitrate = bitrate,
                    size = size,
                    feel = feel,
                ),
                profile = it.profile.copy(
                    username = username,
                    hasProfileUsername = isProfileUsername(username),
                ),
                settings = it.settings.copy(
                    controlPort = controlPort,
                    inputPort = inputPort,
                ),
                pairing = it.pairing.copy(status = "Imported paired forms."),
            )
        }
        reloadControlsFromLocalStore()
        refreshControlsSyncReady()
    }

    /**
     * Drawer open: park the cursor on the section whose pane is showing, and during play
     * pause unless control editing is temporarily capturing a live frame.
     */
    fun onMenuDrawerOpened() {
        menuDrawerOpen = true
        logControl("menuDrawerOpen=true (pads muted for UDP)")
        clearRemotedKeys()
        clearKeyboardButtons()
        resetMenuHats()
        gamepadTracker.reset()
        latestPad = ControllerState()
        _state.update {
            // Opened over the live play surface there is no current pane, so start on
            // Controls the way the old play menu did.
            val target = if (it.playing && !it.playPaneVisible()) {
                NavSection.Controls
            } else {
                it.section
            }
            it.copy(menu = MenuNavigator.atDrawer(menuSections(it), target))
        }
        syncMenuPause()
    }

    /** Drawer sheet closed; stay menu-paused while a gameplay pane remains visible. */
    fun onMenuDrawerClosed() {
        commitStreamPrefsIfLeaving(NavSection.Games, "menu closed")
        menuDrawerOpen = _state.value.playing && _state.value.playPaneVisible()
        backMenuChromeFocused = false
        logControl("menuDrawerOpen=$menuDrawerOpen (drawer sheet closed)")
        resetMenuHats()
        clearRemotedKeys()
        clearKeyboardButtons()
        syncMenuPause()
    }

    /**
     * Absolute pause from UI truth: any play-menu surface open pauses. Never toggles / inverts.
     *
     * Only pause once the client has decoded at least one video frame — early drawer
     * open during stream init must not send EmulatorControl pause (Ryujinx F5 is a
     * toggle; On→Off during boot can leave the emu stuck paused and block cutover).
     *
     * Debounced: a same-frame Open→Closed (scrim eating the menu press, effect restart,
     * etc.) must not send pause=on then pause=off — that pair also desyncs F5.
     */
    private fun syncMenuPause() {
        if (!_state.value.playing) {
            menuPauseJob?.cancel()
            menuPauseJob = null
            lastSentMenuPause = null
            return
        }
        menuPauseJob?.cancel()
        menuPauseJob = viewModelScope.launch(Dispatchers.IO) {
            delay(MENU_PAUSE_DEBOUNCE_MS)
            if (!_state.value.playing) return@launch
            val hasVideo = session?.videoPlayer != null
            val wantPaused = menuDrawerOpen && hasVideo && !_state.value.controls.overlayEditing
            // Initial Closed while playing / drawer open before endpoint bind: do not poke.
            if (lastSentMenuPause == null && !wantPaused) return@launch
            if (lastSentMenuPause == wantPaused) return@launch
            pushEmulatorControls(
                pause = wantPaused,
                force = true,
            )
        }
    }

    /** Game text entry needs a live emulator; this is the only non-menu/P pause path. */
    private fun ensureUnpausedForKeyboard() {
        if (!menuDrawerOpen && lastSentMenuPause != true) return
        menuDrawerOpen = false
        menuPauseJob?.cancel()
        menuPauseJob = null
        if (lastSentMenuPause != true) {
            lastSentMenuPause = false
            updateGameOptions { copy(paused = false) }
            return
        }
        pushEmulatorControls(
            pause = false,
            force = true,
        )
    }

    /**
     * Play-menu pause switch (same absolute On/Off model as fast-forward).
     * Failsafe when menu F5 desyncs: flip Pause to match what you want the game to do.
     * Pause On is ignored until at least one video frame has been decoded.
     * @param force when true, re-send even if UI already matches (host cache may have drifted).
     */
    fun setPaused(enabled: Boolean, force: Boolean = false) {
        if (!_state.value.playing) return
        if (enabled && session?.videoPlayer?.hasDecodedFrames() != true) return
        if (!force && _state.value.gameOptions.paused == enabled) return
        menuPauseJob?.cancel()
        menuPauseJob = null
        pushEmulatorControls(pause = enabled, force = force)
    }

    /**
     * Play-menu / switch latch. Turns FF on and leaves it alone until turned off.
     * Hold input is separate — releasing R2 must not clear this latch.
     * Turning Off clears any sticky hold and force-applies on the host so a desynced
     * Ryujinx Custom@200% can recover when the cache already thinks FF is off.
     */
    fun setFastForward(enabled: Boolean) {
        if (!_state.value.playing) return
        if (!enabled) {
            ffHoldReleaseJob?.cancel()
            ffHoldPressed = false
            gamepadTracker.clearFastForwardHold()
            ffForceNextSend = true
        }
        ffMenuLatched = enabled
        updateGameOptions { copy(fastForward = enabled) }
        publishEffectiveFastForward()
    }

    /**
     * Hold-to-FF from overlay pad, remapped L2/R2, or keyboard Space.
     * Ignored until [ffInputArmed] so stream startup cannot poke the host.
     * Releases are debounced — DualSense trigger noise was flickering hold and
     * desyncing Ryujinx F1 VSync.
     */
    fun setFastForwardHold(held: Boolean) {
        if (!_state.value.playing) return
        if (!ffInputArmed) {
            if (!held) {
                ffHoldPressed = false
            }
            return
        }
        if (held) {
            ffHoldReleaseJob?.cancel()
            ffHoldReleaseJob = null
            if (ffHoldPressed) return
            ffHoldPressed = true
            publishEffectiveFastForward()
            return
        }
        if (!ffHoldPressed) return
        ffHoldReleaseJob?.cancel()
        ffHoldReleaseJob = viewModelScope.launch {
            delay(FF_HOLD_RELEASE_DEBOUNCE_MS)
            if (!_state.value.playing) return@launch
            ffHoldPressed = false
            publishEffectiveFastForward()
        }
    }

    private fun effectiveFastForward(): Boolean = ffMenuLatched || ffHoldPressed

    /**
     * Send EmulatorControl FF only when latch∨hold changes. No Off retries by default —
     * those re-cycled Ryujinx F1 and left Custom@200% stuck while UI showed Off.
     * Explicit menu Off sets [ffForceNextSend] for a one-shot recovery tap.
     */
    private fun publishEffectiveFastForward() {
        if (!_state.value.playing) return
        val want = effectiveFastForward()
        if (lastSentFf == want && !ffForceNextSend) return
        scheduleFastForwardSend()
    }

    /** One-shot DS screen swap via EmulatorControl action (melonDS F6). */
    fun triggerScreenSwap() {
        if (!_state.value.playing) return
        val active = session ?: return
        viewModelScope.launch(Dispatchers.IO) {
            runCatching {
                emulatorControlSendMutex.withLock {
                    if (!_state.value.playing || session !== active) return@withLock
                    active.sendEmulatorControl(action = EmulatorControlAction.ScreenSwap)
                }
            }.onFailure { err ->
                ClientFileLog.append(
                    "EmulatorControl screen_swap failed: ${err.javaClass.simpleName}: ${err.message}",
                )
            }
        }
        ClientFileLog.append("emuControl action=ScreenSwap")
    }

    /**
     * Keyboard P: one-shot pause toggle on the host (F5 / PAUSE_TOGGLE).
     * Updates local paused UI as a mirror only — does not send absolute On/Off.
     */
    /**
     * Multiplayer games are never paused: one player's menu would stop everyone's game.
     * The host refuses it too; skipping it here keeps the UI from showing "paused".
     */
    private fun pauseAllowed(): Boolean =
        session?.ready?.sessionMode != GameSessionMode.Multiplayer

    fun triggerPauseToggle() {
        if (!_state.value.playing) return
        val active = session ?: return
        if (!pauseAllowed()) {
            ClientFileLog.append("emuControl PauseToggle skipped (Multiplayer)")
            return
        }
        menuPauseJob?.cancel()
        menuPauseJob = null
        val next = !_state.value.gameOptions.paused
        lastSentMenuPause = next
        updateGameOptions { copy(paused = next) }
        clearRemotedKeys()
        viewModelScope.launch(Dispatchers.IO) {
            runCatching {
                emulatorControlSendMutex.withLock {
                    if (!_state.value.playing || session !== active) return@withLock
                    active.sendEmulatorControl(action = EmulatorControlAction.PauseToggle)
                }
            }.onFailure { err ->
                ClientFileLog.append(
                    "EmulatorControl pause_toggle failed: ${err.javaClass.simpleName}: ${err.message}",
                )
            }
        }
        ClientFileLog.append("emuControl action=PauseToggle uiPaused=$next")
    }

    /**
     * Single owner for desired pause → host EmulatorControlPlane.
     * Fast-forward is owned only by [setFastForward] / [setFastForwardHold].
     * @param pause null = leave Unchanged on the wire; non-null updates UI + sends On/Off
     * @param force ask host to re-apply pause even if its cache already matches
     */
    private fun pushEmulatorControls(
        pause: Boolean? = null,
        force: Boolean = false,
    ) {
        if (!_state.value.playing) return
        val active = session ?: return
        if (pause == true && !pauseAllowed()) {
            ClientFileLog.append("emuControl pause skipped (Multiplayer)")
            return
        }
        if (pause != null) {
            lastSentMenuPause = pause
            updateGameOptions { copy(paused = pause) }
        }
        // Remoted P/Space must not fight absolute pause intents on the same session.
        clearRemotedKeys()
        val pauseWire = when (pause) {
            true -> EmulatorControlState.On
            false -> EmulatorControlState.Off
            null -> EmulatorControlState.Unchanged
        }
        if (pauseWire == EmulatorControlState.Unchanged) {
            return
        }
        val requestedPause = pause
        viewModelScope.launch(Dispatchers.IO) {
            runCatching {
                emulatorControlSendMutex.withLock {
                    if (!_state.value.playing || session !== active) return@withLock
                    if (requestedPause != null && lastSentMenuPause != requestedPause) {
                        ClientFileLog.append(
                            "emuControl stale pause skipped pause=$requestedPause current=$lastSentMenuPause",
                        )
                        return@withLock
                    }
                    active.sendEmulatorControl(
                        pause = pauseWire,
                        force = force,
                    )
                }
            }.onFailure { err ->
                ClientFileLog.append(
                    "EmulatorControl send failed: ${err.javaClass.simpleName}: ${err.message}",
                )
            }
        }
        ClientFileLog.append(
            "emuControl push pause=${pause ?: "-"} ff=- force=$force",
        )
    }

    /**
     * Desktop "Resync A/V" fallback: restart Opus so audio meets the live video edge.
     * Rate-limited to once per 15s (same as desktop client). Video is not touched.
     * Does not touch pause or FF.
     */
    fun resyncAv() {
        if (!_state.value.playing) {
            _state.update { it.copy(status = "Join a session before resyncing A/V.") }
            return
        }
        viewModelScope.launch(Dispatchers.IO) {
            val status = when (tryResyncAudio(manual = true)) {
                1 -> "Realigned audio to video."
                0 -> "A/V resync cooling down… try again shortly."
                else -> "A/V resync failed (no audio stream?)."
            }
            _state.update { it.copy(status = status) }
        }
    }

    /**
     * Same audio-only restart as the Resync button. Call only from a background
     * coroutine — never inline on the heartbeat loop (that blocked and felt like
     * a multi-second game freeze).
     * @return 1 ok, 0 cooling down, -1 failed
     */
    private fun tryResyncAudio(manual: Boolean): Int {
        val now = System.currentTimeMillis()
        if (lastAvResyncAtMs > 0L && now - lastAvResyncAtMs < AV_RESYNC_MIN_INTERVAL_MS) {
            return 0
        }
        val ok = runCatching { session?.resyncAudio() == true }.getOrDefault(false)
        if (!ok) {
            return -1
        }
        lastAvResyncAtMs = now
        zeroFrameStreak = 0
        audioRealignAfterVideoStall = false
        ClientFileLog.append(
            if (manual) "A/V resync: audio restarted"
            else "A/V resync (auto): audio restarted",
        )
        return 1
    }

    /**
     * After a video stall (≥3 zero-frame heartbeats), fire the same async audio
     * restart as the Resync button when frames return — never block heartbeat.
     * Does not touch pause or FF.
     */
    private fun noteHeartbeatFrames(active: JoinedPlaySession, framesDelta: Int) {
        val video = active.videoPlayer ?: return
        if (active.audioPlayer == null) return
        if (video.hasDecodedFrames()) {
            if (!everDecodedVideoFrames) {
                everDecodedVideoFrames = true
                // Client + host both start Off; arm hold input only after video is live.
                ffInputArmed = true
                lastSentFf = false
                ClientFileLog.append("emuControl FF armed (hold+latch); default off")
            }
        }
        if (!everDecodedVideoFrames) return

        if (framesDelta == 0) {
            ++zeroFrameStreak
            if (zeroFrameStreak >= AV_STALL_ZERO_FRAME_HEARTBEATS) {
                audioRealignAfterVideoStall = true
            }
            return
        }
        zeroFrameStreak = 0
        if (!audioRealignAfterVideoStall) return
        audioRealignAfterVideoStall = false
        viewModelScope.launch(Dispatchers.IO) {
            if (tryResyncAudio(manual = false) == 1) {
                _state.update {
                    it.copy(status = "Video recovered; restarted audio to match (lip-sync).")
                }
            }
        }
    }

    private fun resetAvStallState() {
        zeroFrameStreak = 0
        audioRealignAfterVideoStall = false
        everDecodedVideoFrames = false
        lastAvResyncAtMs = 0L
    }

    private fun scheduleFastForwardSend() {
        ffJob?.cancel()
        ffJob = viewModelScope.launch(Dispatchers.IO) {
            delay(FF_COALESCE_MS)
            if (!_state.value.playing) return@launch
            val latest = effectiveFastForward()
            val force = ffForceNextSend && !latest
            if (lastSentFf == latest && !force) return@launch
            val elapsed = System.currentTimeMillis() - lastFfSendAtMs
            if (lastFfSendAtMs > 0L && elapsed < FF_MIN_INTERVAL_MS) {
                delay(FF_MIN_INTERVAL_MS - elapsed)
            }
            if (!_state.value.playing) return@launch
            val finalWant = effectiveFastForward()
            val finalForce = ffForceNextSend && !finalWant
            if (lastSentFf == finalWant && !finalForce) return@launch
            val active = session ?: return@launch
            lastSentFf = finalWant
            lastFfSendAtMs = System.currentTimeMillis()
            ffForceNextSend = false
            runCatching {
                emulatorControlSendMutex.withLock {
                    if (!_state.value.playing || session !== active || lastSentFf != finalWant) {
                        return@withLock
                    }
                    active.sendEmulatorControl(
                        fastForward = if (finalWant) EmulatorControlState.On else EmulatorControlState.Off,
                        force = finalForce,
                    )
                }
            }.onFailure { err ->
                ClientFileLog.append(
                    "EmulatorControl FF send failed: ${err.javaClass.simpleName}: ${err.message}",
                )
                lastSentFf = null
            }
            ClientFileLog.append(
                "emuControl push pause=- ff=$finalWant force=$finalForce " +
                    "(latch=$ffMenuLatched hold=$ffHoldPressed)",
            )
        }
    }

    private fun resetFastForwardSendState() {
        ffJob?.cancel()
        ffJob = null
        ffHoldReleaseJob?.cancel()
        ffHoldReleaseJob = null
        ffMenuLatched = false
        ffHoldPressed = false
        ffForceNextSend = false
        ffInputArmed = false
        lastSentFf = null
        lastFfSendAtMs = 0L
    }

    fun connect() {
        val snap = _state.value
        val route = snap.client.route
        route.problem()?.let { problem ->
            showStatus(problem)
            return
        }
        val primary = route.primary
        val port = snap.settings.controlPort.toIntOrNull() ?: Protocol.DEFAULT_CONTROL_PORT
        val sessionUser = sessionUsernameOrNull()
        if (sessionUser == null && snap.client.password.isNotEmpty()) {
            _state.update {
                it.copy(status = "Set a Profile username before connecting with a password.", section = NavSection.Profile, profile = it.profile.copy(passwordStatus = "Username required — blank falls through to a throwaway “android” save."))
            }
            return
        }
        // Persist primary host/ports only. Alt is owned by onAltHostChange.
        // Username is owned by onUsernameChange — never overwrite with a blank field.
        prefs.edit()
            .apply { if (route.isDirect) putString(KEY_HOST, primary) }
            .putString(KEY_CONTROL_PORT, snap.settings.controlPort)
            .putString(KEY_INPUT_PORT, snap.settings.inputPort)
            .apply()

        viewModelScope.launch {
            val fetchingStatus = "Fetching catalog from $primary:$port…"
            _state.update { it.copy(busy = true, status = fetchingStatus) }
            clearLobbyPresence()
            val username = sessionUser
            val password = snap.client.password
            runCatching {
                val knownRev = snap.games.catalogRevision
                val knownGames = snap.games.catalogCacheGames.ifEmpty { snap.games.items }
                hostConnection.reach(
                    route,
                    port,
                    purpose = "connect",
                    working = fetchingStatus,
                    fallback = { "Host IP unreachable; trying Alt IP $it:$port…" },
                    status = ::showStatus,
                ) { host ->
                    if (password.isNotEmpty() && username != null) {
                        CatalogFetcher.fetchAndHoldPresence(
                            host,
                            port,
                            username,
                            password,
                            knownRevision = knownRev,
                            knownGames = knownGames,
                            knownBlocksRevision = snap.games.blocksRevision,
                            knownBlockedIds = snap.games.blockedGameIds,
                        )
                    } else {
                        CatalogFetcher.fetch(
                            host,
                            port,
                            knownRevision = knownRev,
                            knownGames = knownGames,
                        ) to null
                    }
                }
            }.onSuccess { (host, fetched) ->
                val (catalog, presence) = fetched
                lobbyPresence = presence
                // Presence means the host took this name with its password: it is a profile
                // now, and only now may it keep controls of its own.
                if (presence != null && username != null) {
                    confirmProfileUsername(username)
                    reloadControlsFromLocalStore()
                }
                ClientFileLog.append("Catalog loaded: ${catalog.games.size} games from $host:$port")
                if (inputPolicy().closeMenuRailWhenEnteringGames) menuDrawerOpen = false
                val recentIds = loadRecentGameIds(route.recentsHost(host), snap.settings.controlPort)
                val expanded = if (recentIds.any { id -> catalog.games.any { it.id == id } }) {
                    setOf(RECENT_GROUP)
                } else {
                    emptySet()
                }
                val presenceNote = if (presence != null) {
                    " Connected on host."
                } else {
                    " (enter password to register Connected on host)."
                }
                val viaAlt = !host.equals(primary, ignoreCase = true)
                _state.update {
                    it.copy(
                        busy = false,
                        connected = true,
                        // Host IP / Alt IP prefs stay as entered; art/join use reachable host.
                        section = NavSection.Games,
                        games = it.games.copy(
                            items = catalog.games,
                            catalogRevision = catalog.catalogRevision,
                            catalogCacheGames = catalog.cacheGames,
                            blocksRevision = catalog.blocksRevision,
                            blockedGameIds = catalog.blockedGameIds,
                            recentGameIds = recentIds,
                            expandedSystems = expanded,
                            artByAssetKey = emptyMap(),
                        ),
                        status = "Loaded ${catalog.games.size} games from $host" +
                            (if (viaAlt) " (Alt IP)" else "") +
                            " (rev ${catalog.catalogRevision}).$presenceNote",
                        controls = it.controls.copy(
                            syncReady = profileUsernameOrNull() != null && presence != null,
                        ),
                    )
                }
                startArtPrefetch(catalog.games, host, port, catalog.catalogRevision)
            }.onFailure { err ->
                clearLobbyPresence()
                _state.update {
                    it.copy(busy = false, connected = false, status = "Connect failed: ${err.message ?: err}")
                }
            }
        }
    }

    private fun startArtPrefetch(
        games: List<GameInfo>,
        host: String,
        controlPort: Int,
        catalogRevision: Long,
    ) {
        artJob?.cancel()
        val cacheDir = File(getApplication<Application>().cacheDir, "archstreamer")
        artJob = viewModelScope.launch(Dispatchers.IO) {
            ArtFetcher.prefetchAll(
                host = host,
                controlPort = controlPort,
                games = games,
                cacheDir = cacheDir,
                catalogRevision = catalogRevision,
                isActive = { isActive && _state.value.connected },
            ) { assetKey, bitmap ->
                updateGames {
                    copy(artByAssetKey = artByAssetKey + (assetKey to bitmap))
                }
            }
        }
    }

    fun disconnect() {
        artJob?.cancel()
        artJob = null
        clearLobbyPresence()
        endSession()
        rehydrateUsernameFromPrefs()
        _state.update {
            it.copy(
                playing = false,
                connected = false,
                section = NavSection.Client,
                // Keep catalogRevision + catalogCacheGames so the next Connect can
                // take the host unchanged short-circuit without an empty UI.
                games = it.games.copy(
                    items = it.games.catalogCacheGames.ifEmpty { it.games.items },
                    selected = null,
                    artByAssetKey = emptyMap(),
                    expandedSystems = emptySet(),
                ),
                stream = it.stream.copy(mediaHint = ""),
                session = it.session.copy(videoPlayer = null, softKeyboard = null),
                status = "Disconnected.",
            )
        }
    }

    private fun prepareControllerForPlay(): Boolean {
        if (!inputPolicy().requireControllerForPlay) return true
        refreshPhysicalPads(preferPhysical = true)
        if (_state.value.controls.physicalPadConnected) return true
        _state.update {
            it.copy(
                status = "Connect a controller before starting a game on TV.",
                section = NavSection.Games,
            )
        }
        return false
    }

    fun startGame(game: GameInfo) = joinGame(game, switchFrom = null)

    /** Move the running game to the connection that is chosen now, and rejoin it there. */
    fun switchConnection() {
        val snap = _state.value
        val from = snap.client.activeRoute ?: return
        val game = snap.games.selected ?: return
        if (!snap.playing || snap.busy) return
        val problem = hostConnection.switchProblem(from, snap.client.route).orEmpty()
        updateClient { copy(switchNote = problem) }
        if (problem.isEmpty()) joinGame(game, switchFrom = from)
    }

    /** The host says so while it still counts the old connection as live. */
    private fun seatStillHeld(error: Throwable): Boolean {
        val message = error.message.orEmpty()
        return message.contains("already has an active session", ignoreCase = true) ||
            message.contains("reconnect", ignoreCase = true) ||
            message.contains("reserving", ignoreCase = true)
    }

    /**
     * Join [game], or with [switchFrom] move it from that route to the chosen one. A switch
     * does not tell the host that the player left, so their seat is kept.
     */
    private fun joinGame(game: GameInfo, switchFrom: HostRoute?) {
        var snap = _state.value
        val route = snap.client.route
        route.problem()?.let { problem ->
            _state.update {
                it.copy(status = problem, section = if (switchFrom == null) NavSection.Client else it.section)
            }
            return
        }
        val controlPort = snap.settings.controlPort.toIntOrNull() ?: Protocol.DEFAULT_CONTROL_PORT
        val inputPort = snap.settings.inputPort.toIntOrNull() ?: Protocol.DEFAULT_INPUT_PORT
        val username = sessionUsernameOrNull()
        if (username == null) {
            _state.update {
                it.copy(status = "Set a Profile username before joining — saves are keyed by that name.", section = NavSection.Profile, profile = it.profile.copy(passwordStatus = "Username required (never join as the “android” placeholder)."))
            }
            return
        }
        val password = snap.client.password
        if (password.isEmpty()) {
            _state.update {
                it.copy(status = "Enter your password on the Client tab.", section = NavSection.Client, profile = it.profile.copy(passwordStatus = "Password required before joining."))
            }
            return
        }
        if (!prepareControllerForPlay()) return
        snap = _state.value
        // Reclaiming a held seat must repeat the mode that seat was taken in, whatever the
        // switch says now; the host matches reconnects on game and mode.
        val sessionMode = when {
            switchFrom != null || snap.games.reconnectHintGameId == game.id -> snap.games.lastStartMode
            snap.games.multiplayer -> GameSessionMode.Multiplayer
            else -> GameSessionMode.SinglePlayer
        }
        val startingStatus = if (switchFrom != null) {
            "Rejoining ${game.title()}…"
        } else if (sessionMode == GameSessionMode.Multiplayer) {
            "Waiting for another player to start ${game.title()} in Multiplayer…"
        } else {
            "Starting ${game.title()}…"
        }

        viewModelScope.launch {
            _state.update {
                it.copy(busy = true, status = startingStatus, games = it.games.copy(selected = game, lastStartMode = sessionMode), session = it.session.copy(softKeyboard = null))
            }
            runCatching {
                withContext(Dispatchers.IO) {
                    clearLobbyPresence()
                    if (switchFrom == null) {
                        endSessionLocked()
                    } else {
                        endSession(sendLeave = false)
                        updateSession { copy(videoPlayer = null) }
                        // Lets the host see the old connection close before its tunnel goes.
                        delay(SWITCH_CLOSE_MS)
                    }
                    val preferPhysical = snap.controls.usePhysicalController
                    val pads = PhysicalGamepad.connectedPads()
                    val usePad = preferPhysical && pads.isNotEmpty()
                    val pad = pads.firstOrNull()
                    val join: suspend (String) -> JoinedPlaySession = { host ->
                        SessionJoiner.join(
                            host,
                            controlPort,
                            inputPort,
                            username,
                            password,
                            game,
                            sessionMode = sessionMode,
                            receiveAudio = snap.stream.receiveAudio,
                            displayLayout = DisplayLayoutPreference.Landscape.id,
                            controllerName = if (usePad) {
                                pad?.name ?: "Android Gamepad"
                            } else {
                                "Android Touch Pad"
                            },
                            controllerGuid = if (usePad) {
                                pad?.descriptor ?: "android-pad-0"
                            } else {
                                "android-touch-0"
                            },
                            knownCatalogRevision = snap.games.catalogRevision,
                            knownBlocksRevision = snap.games.blocksRevision,
                            device = clientDeviceCapabilities(),
                            onPasswordChangeRequired = {
                                val latch = java.util.concurrent.CountDownLatch(1)
                                passwordChangeLatch = latch
                                passwordChangeResult = ""
                                updateProfile { copy(forcePasswordChange = true, forcePasswordDraft = "", forcePasswordConfirm = "", passwordStatus = "Host requires a new password.") }
                                latch.await()
                                passwordChangeLatch = null
                                passwordChangeResult.also {
                                    require(it.isNotEmpty()) { "password change cancelled" }
                                }
                            },
                        )
                    }
                    val fallback = { address: String -> "Host IP unreachable; joining via Alt IP $address…" }
                    if (switchFrom == null) {
                        val reached = hostConnection.reach(
                            route,
                            controlPort,
                            purpose = "join",
                            working = startingStatus,
                            fallback = fallback,
                            status = ::showStatus,
                            attempt = join,
                        )
                        HostConnection.Switched(route, reached, problem = null)
                    } else {
                        hostConnection.switchOver(
                            from = switchFrom,
                            to = route,
                            port = controlPort,
                            working = startingStatus,
                            fallback = fallback,
                            status = ::showStatus,
                            seatHeld = ::seatStillHeld,
                            attempt = join,
                        )
                    }
                }
            }.onSuccess { (used, reached, switchProblem) ->
                val (host, joined) = reached
                session = joined
                if (switchProblem != null) {
                    changeConnection { copy(type = used.settings.type) }
                    updateClient { copy(switchNote = "Stayed on ${used.settings.type.label}. $switchProblem") }
                    Toast.makeText(
                        getApplication(),
                        "Stayed on ${used.settings.type.label}. $switchProblem",
                        Toast.LENGTH_LONG,
                    ).show()
                }
                menuDrawerOpen = false
                backMenuChromeFocused = false
                resetMenuHats()
                clearRemotedKeys()
                clearKeyboardButtons()
                // The host let this name into a session with its password, so it is a
                // profile even if Connect was made without one.
                confirmProfileUsername(username)
                applyStreamPrefsToSession()
                startInputLoop()
                startHeartbeatLoop()
                startControlLoop()
                joined.takePendingSoftKeyboard()?.let { showSoftKeyboard(it) }
                val media = joined.media
                sessionSystemKey = game.systemKey
                sessionFamily = OverlaySystemFamily.fromSystemKey(game.systemKey)
                val profile = profileFor(sessionFamily)
                val mapProfile = mapProfileFor(sessionFamily)
                val recentIds = rememberRecentGame(
                    game.id,
                    used.recentsHost(host),
                    snap.settings.controlPort,
                )
                val mediaHint = run {
                    val video = joined.videoPlayer
                    val audio = joined.audioPlayer
                    when {
                        video != null && audio != null ->
                            "Video :${video.port} · Audio :${audio.port}"
                        video != null ->
                            "Video UDP :${video.port} (no audio URI — check Receive audio)"
                        media != null ->
                            "No video bind — ${media.videoUri}"
                        else ->
                            "No MediaEndpoint from host"
                    }
                }
                val discStatus = if (game.playlistDiscs.size >= 2) {
                    "Disc 1 / ${game.playlistDiscs.size}"
                } else {
                    ""
                }
                val orientation = _state.value.controls.overlayOrientation
                _state.update {
                    val client = it.client.copy(host = used.hostAfterReaching(host))
                    it.copy(
                        busy = false,
                        playing = true,
                        section = NavSection.Games,
                        status = "Playing ${game.title()}",
                        client = client.copy(activeRoute = client.route),
                        games = it.games.copy(
                            recentGameIds = recentIds,
                            reconnectHintGameId = null,
                        ),
                        stream = it.stream.copy(mediaHint = mediaHint),
                        menu = it.menu.copy(inOptions = false, editing = false),
                        controls = it.controls.copy(
                            padLayout = profile.resolveLayout(game.systemKey),
                            overlayOpacity = profile.clampedOpacity(),
                            swapNw = mapProfile.swapNw,
                            swapSe = mapProfile.swapSe,
                            overlayItems = profile.resolveItems(game.systemKey, orientation),
                            overlayEditing = false,
                            editingOverlayFamily = sessionFamily,
                            editingOverlayProfile = profile,
                            editingMapProfile = mapProfile,
                            syncReady = profileUsernameOrNull() != null,
                        ),
                        gameOptions = it.gameOptions.copy(
                            playlistDiscs = game.playlistDiscs,
                            discIndex = 0,
                            discStatus = discStatus,
                            linkCapable = systemSupportsLink(game.systemKey),
                            linkPeerDraft = "",
                            linkStatus = "",
                            linkStatusKind = null,
                            paused = false,
                            fastForward = false,
                        ),
                        session = it.session.copy(videoPlayer = joined.videoPlayer),
                    )
                }
                // Grace reconnect / fresh join: pause Off only. FF stays default Off on
                // both sides — do not poke F1 during stream init (hold arms after first frame).
                lastSentMenuPause = false
                resetFastForwardSendState()
                viewModelScope.launch(Dispatchers.IO) {
                    pushEmulatorControls(pause = false, force = false)
                }
            }.onFailure { err ->
                val msg = err.message ?: err.toString()
                val canReconnect = switchFrom != null || seatStillHeld(err)
                _state.update {
                    it.copy(
                        busy = false,
                        playing = false,
                        section = NavSection.Games,
                        status = if (canReconnect) {
                            "Host still has your seat for ~60s. Tap ${game.title()} again to reconnect " +
                                "(same username). Leave session ends it immediately."
                        } else {
                            "Start failed: $msg"
                        },
                        games = it.games.copy(
                            reconnectHintGameId = if (canReconnect) game.id else null,
                        ),
                        controls = it.controls.copy(padLayout = PadLayout.Standard),
                        session = it.session.copy(videoPlayer = null, softKeyboard = null),
                    )
                }
            }
        }
    }

    fun onPadState(state: ControllerState) {
        val snap = _state.value
        if (snap.controls.physicalInputActive) {
            if (state.buttons != 0 ||
                state.leftTrigger != 0 ||
                state.rightTrigger != 0 ||
                state.leftX.toInt() != 0 ||
                state.leftY.toInt() != 0
            ) {
                logControl(
                    "overlay ignored (physicalInputActive) ${formatPad(state)} " +
                        "pad=${snap.controls.physicalPadLabel.ifBlank { "?" }}",
                )
            }
            return
        }
        // Shared face swaps from ControllerMapProfile (same as physical).
        overlayPad.ingestFixed(state)
    }

    /** Shared map-aware action for overlay chrome while playing. */
    fun playOverlayAction(item: OverlayItem): OverlayAction =
        overlayPad.playActionFor(item)

    /** Remoted DS stylus; coords are normalized 0..65535 within the bottom screen. */
    fun onDsTouch(normX: Int, normY: Int, pressed: Boolean) {
        if (!_state.value.playing || session == null) return
        // Cap so a stuck gesture cannot grow without bound.
        while (pendingDsTouches.size >= 32) {
            pendingDsTouches.poll()
        }
        pendingDsTouches.add(Triple(normX, normY, pressed))
    }

    fun leavePlay() {
        ClientFileLog.conn("leavePlay")
        menuDrawerOpen = false
        lastSentMenuPause = null
        resetAvStallState()
        pendingDsTouches.clear()
        clearRemotedKeys()
        clearKeyboardButtons()
        latestPad = ControllerState()
        endSession()
        _state.update {
            it.copy(
                playing = false,
                section = NavSection.Games,
                status = "Left session.",
                games = it.games.copy(
                    selected = null,
                    reconnectHintGameId = null,
                ),
                stream = it.stream.copy(mediaHint = ""),
                controls = it.controls.copy(
                    padLayout = PadLayout.Standard,
                    overlayItems = OverlayPresets.forLayout(PadLayout.Standard),
                    overlayEditing = false,
                ),
                gameOptions = it.gameOptions.copy(
                    fastForward = false,
                    paused = false,
                    playlistDiscs = emptyList(),
                    discIndex = 0,
                    discStatus = "",
                    linkCapable = false,
                    linkPeerDraft = "",
                    linkStatus = "",
                    linkStatusKind = null,
                ),
                session = it.session.copy(
                    videoPlayer = null,
                    softKeyboard = null,
                    dsScreenLayout = null,
                ),
            )
        }
        refreshPhysicalPads()
    }

    fun onLinkPeerChange(value: String) {
        updateGameOptions { copy(linkPeerDraft = value) }
    }

    fun requestDiscSetIndex(index: Int) {
        val game = _state.value.games.selected ?: return
        val discs = _state.value.gameOptions.playlistDiscs
        if (!_state.value.playing || discs.size < 2) return
        val clamped = index.coerceIn(0, discs.lastIndex)
        viewModelScope.launch(Dispatchers.IO) {
            runCatching {
                session?.sendDiscControl(game.id, DiscControlAction.SetIndex, clamped)
            }.onFailure { err ->
                updateGameOptions { copy(discStatus = "Disc failed: ${err.message ?: err}") }
            }
        }
    }

    fun requestDiscNext() {
        val game = _state.value.games.selected ?: return
        if (!_state.value.playing || _state.value.gameOptions.playlistDiscs.size < 2) return
        viewModelScope.launch(Dispatchers.IO) {
            runCatching {
                session?.sendDiscControl(game.id, DiscControlAction.Next)
            }.onFailure { err ->
                updateGameOptions { copy(discStatus = "Disc failed: ${err.message ?: err}") }
            }
        }
    }

    fun requestDiscPrev() {
        val game = _state.value.games.selected ?: return
        if (!_state.value.playing || _state.value.gameOptions.playlistDiscs.size < 2) return
        viewModelScope.launch(Dispatchers.IO) {
            runCatching {
                session?.sendDiscControl(game.id, DiscControlAction.Prev)
            }.onFailure { err ->
                updateGameOptions { copy(discStatus = "Disc failed: ${err.message ?: err}") }
            }
        }
    }

    fun requestLink() {
        val snap = _state.value
        val game = snap.games.selected ?: return
        if (!snap.playing || !snap.gameOptions.linkCapable) return
        val peer = snap.gameOptions.linkPeerDraft.trim()
        if (peer.isEmpty()) {
            updateGameOptions { copy(linkStatus = "Enter the other player's username.") }
            return
        }
        viewModelScope.launch(Dispatchers.IO) {
            runCatching {
                session?.sendLinkRequest(game.id, peer, LinkAction.Request)
            }.onFailure { err ->
                updateGameOptions { copy(linkStatus = "Link failed: ${err.message ?: err}") }
            }
        }
    }

    fun cancelLink() {
        val snap = _state.value
        val game = snap.games.selected ?: return
        if (!snap.playing || !snap.gameOptions.linkCapable) return
        viewModelScope.launch(Dispatchers.IO) {
            runCatching {
                session?.sendLinkRequest(game.id, "", LinkAction.Cancel)
            }.onFailure { err ->
                updateGameOptions { copy(linkStatus = "Link cancel failed: ${err.message ?: err}") }
            }
        }
    }

    /** Manual escape hatch (request_id=0) — same as desktop Controls pad OSK. */
    fun openManualSoftKeyboard() {
        if (session == null || !_state.value.playing) {
            _state.update { it.copy(status = "Start a session before opening the soft keyboard.") }
            return
        }
        ensureUnpausedForKeyboard()
        showSoftKeyboard(
            SoftKeyboardRequest(
                requestId = 0L,
                prompt = "Software Keyboard",
                initialText = "",
                maxLength = 12,
            ),
        )
    }

    fun submitSoftKeyboard(text: String) {
        val request = _state.value.session.softKeyboard ?: return
        val maxLen = request.maxLength.coerceIn(1, 64)
        val cleaned = sanitizeSoftKeyboardText(text, maxLen).trim()
        updateSession { copy(softKeyboard = null) }
        if (cleaned.isEmpty()) {
            cancelSoftKeyboard()
            return
        }
        val response = SoftKeyboardResponse(
            requestId = request.requestId,
            accepted = true,
            text = cleaned,
        )
        viewModelScope.launch(Dispatchers.IO) {
            runCatching { session?.sendSoftKeyboardResponse(response) }
                .onFailure { err ->
                    _state.update {
                        it.copy(status = "Soft keyboard send failed: ${err.message ?: err}")
                    }
                }
        }
        _state.update {
            it.copy(status = "Sent soft keyboard text (${cleaned.length} chars).")
        }
    }

    fun cancelSoftKeyboard() {
        val request = _state.value.session.softKeyboard
        updateSession { copy(softKeyboard = null) }
        if (request == null) return
        // Host-driven cancel: empty + not accepted. Watcher must not invent text;
        // if the game dialog is still Ready it publishes another SoftKeyboardRequest.
        if (request.requestId != 0L) {
            val response = SoftKeyboardResponse(
                requestId = request.requestId,
                accepted = false,
                text = "",
            )
            viewModelScope.launch(Dispatchers.IO) {
                runCatching { session?.sendSoftKeyboardResponse(response) }
            }
        }
    }

    private fun showSoftKeyboard(request: SoftKeyboardRequest) {
        val current = _state.value.session.softKeyboard
        // Avoid rebuilding (and wiping typed text) for a duplicate host poll of the same id.
        if (current != null && current.requestId == request.requestId && request.requestId != 0L) {
            return
        }
        ensureUnpausedForKeyboard()
        clearRemotedKeys()
        clearKeyboardButtons()
        _state.update {
            it.copy(status = if (request.prompt.isBlank()) {
                    "Host requested software keyboard."
                } else {
                    "Host requested software keyboard: ${request.prompt}"
                }, session = it.session.copy(softKeyboard = request))
        }
    }

    private fun startInputLoop() {
        inputJob?.cancel()
        inputJob = viewModelScope.launch(Dispatchers.IO) {
            // Poll often so short taps are not missed; only spam UDP on change.
            // Idle keepalive ~25 Hz (desktop keeps ~250 Hz — fine on LAN PC, wasteful on phone).
            val pollMs = 4L
            val keepaliveMs = 40L
            val changeCopies = 3
            var lastSent = ControllerState()
            var haveLast = false
            var lastSendAtMs = 0L
            var lastSentKeys = -1
            var lastKeysSendAtMs = 0L
            while (isActive) {
                val active = session ?: break
                // Drain stylus first so press+release in one poll both go out.
                while (true) {
                    val touch = pendingDsTouches.poll() ?: break
                    runCatching {
                        active.sendTouch(touch.first, touch.second, touch.third)
                    }.onFailure { err ->
                        ClientFileLog.append(
                            "Touch send failed: ${err.javaClass.simpleName}: ${err.message}",
                        )
                    }
                }
                val pad = padForSend()
                val now = System.currentTimeMillis()
                val changed = !haveLast || !pad.sameControlsAs(lastSent)
                val dueKeepalive = haveLast && (now - lastSendAtMs) >= keepaliveMs
                if (changed || dueKeepalive || !haveLast) {
                    val copies = if (changed || !haveLast) changeCopies else 1
                    if (changed || !haveLast) {
                        logControl(
                            "udp pad ${formatPad(pad)} copies=$copies " +
                                "menuOpen=$menuDrawerOpen " +
                                "kbButtons=0x${keyboardButtonBits.get().toString(16)} " +
                                "physicalActive=${_state.value.controls.physicalInputActive}",
                        )
                    }
                    val sentOk = runCatching {
                        active.sendControllerCopies(localPlayer = 0, state = pad, copies = copies)
                    }.onFailure { err ->
                        ClientFileLog.append(
                            "Input send failed: ${err.javaClass.simpleName}: ${err.message}",
                        )
                    }.isSuccess
                    // Only advance "last sent" on success so a failed edge is retried.
                    if (sentOk) {
                        lastSent = pad
                        haveLast = true
                        lastSendAtMs = now
                    } else if (changed || !haveLast) {
                        logControl("udp pad send FAILED ${formatPad(pad)}")
                    }
                }
                val keys =
                    if (menuDrawerOpen || _state.value.session.softKeyboard != null) {
                        0
                    } else {
                        remotedKeysHeld.get()
                    }
                val keysChanged = keys != lastSentKeys
                val keysKeepalive = lastSentKeys >= 0 && (now - lastKeysSendAtMs) >= keepaliveMs
                if (keysChanged || keysKeepalive || lastSentKeys < 0) {
                    if (keysChanged || lastSentKeys < 0) {
                        logControl(
                            "udp keys=0x${keys.toString(16)} " +
                                "menuOpen=$menuDrawerOpen osk=${_state.value.session.softKeyboard != null}",
                        )
                    }
                    val keysOk = runCatching {
                        active.sendKeyboard(keys)
                    }.onFailure { err ->
                        ClientFileLog.append(
                            "Keyboard send failed: ${err.javaClass.simpleName}: ${err.message}",
                        )
                    }.isSuccess
                    if (keysOk) {
                        lastSentKeys = keys
                        lastKeysSendAtMs = now
                    }
                }
                delay(pollMs)
            }
        }
    }

    private fun startHeartbeatLoop() {
        heartbeatJob?.cancel()
        resetAvStallState()
        heartbeatJob = viewModelScope.launch(Dispatchers.IO) {
            while (isActive) {
                val active = session ?: break
                val frames = runCatching { active.sendHeartbeat() }.getOrElse { failed ->
                    failPlaySession(
                        message = "Connection lost (heartbeat): ${failed.message ?: failed}",
                        sendLeave = false,
                    )
                    return@launch
                }
                noteHeartbeatFrames(active, frames)
                // Drawer may have opened before the first decoded frame; apply pause once
                // frames exist so we still pause for a long-open menu after init.
                if (menuDrawerOpen &&
                    lastSentMenuPause != true &&
                    active.videoPlayer?.hasDecodedFrames() == true
                ) {
                    syncMenuPause()
                }
                delay(1_000L)
            }
        }
    }

    private fun startControlLoop() {
        controlJob?.cancel()
        controlJob = viewModelScope.launch(Dispatchers.IO) {
            while (isActive) {
                val packet = runCatching {
                    session?.tryReceiveControl(timeoutMs = 500)
                }.getOrElse { err ->
                    failPlaySession(
                        message = "Connection lost: ${err.message ?: err}. " +
                            "Tap the same game within ~60s to reconnect (same username).",
                        sendLeave = false,
                    )
                    return@launch
                }
                when (packet) {
                    is IncomingPacket.ControlsDb,
                    is IncomingPacket.ControlsDbAck,
                    -> {
                        val waiter = controlsSyncWaiter.getAndSet(null)
                        if (waiter != null) {
                            waiter.complete(packet)
                        }
                    }
                    is IncomingPacket.SoftKeyboard -> showSoftKeyboard(packet.value)
                    is IncomingPacket.DsScreens -> {
                        updateSession { copy(dsScreenLayout = packet.value) }
                    }
                    is IncomingPacket.DiscControl -> {
                        val response = packet.value
                        updateGameOptions { copy(discIndex = response.discIndex.coerceAtLeast(0), discStatus = if (response.ok) {
                                    response.message.ifBlank {
                                        "Disc ${response.discIndex + 1} / ${response.discCount}"
                                    }
                                } else {
                                    "Disc failed: ${response.message}"
                                }) }
                    }
                    is IncomingPacket.Link -> {
                        val response = packet.value
                        val prefix = when {
                            !response.ok -> "Link failed"
                            response.status == LinkStatus.Matched -> "Link matched"
                            response.status == LinkStatus.Pending -> "Link pending"
                            response.status == LinkStatus.Cancelled -> "Link cancelled"
                            else -> "Link"
                        }
                        _state.update {
                            it.copy(gameOptions = it.gameOptions.copy(linkStatusKind = response.status, linkStatus = if (response.message.isNotBlank()) {
                                    "$prefix: ${response.message}"
                                } else {
                                    prefix
                                }))
                        }
                    }
                    is IncomingPacket.VideoPending -> {
                        val ok = session?.beginVideoPending(packet.videoUri) == true
                        if (!ok) {
                            ClientFileLog.append(
                                "Video staging bind failed for ${packet.videoUri}",
                            )
                        }
                    }
                    is IncomingPacket.Media -> {
                        val promoted = session?.promoteVideo(packet.value)
                        if (promoted != null) {
                            _state.update {
                                it.copy(stream = it.stream.copy(mediaHint = "Video UDP :${promoted.port}"), session = it.session.copy(videoPlayer = promoted))
                            }
                            // Staging Ready means frames exist; apply deferred drawer pause.
                            if (menuDrawerOpen) syncMenuPause()
                        }
                    }
                    is IncomingPacket.Ended -> {
                        val reason = packet.value.reason
                        failPlaySession(
                            message = "Session ended: $reason",
                            sendLeave = false,
                            reconnectHint = true,
                        )
                        return@launch
                    }
                    is IncomingPacket.Error -> {
                        _state.update {
                            it.copy(status = "Host error: ${packet.value.message}")
                        }
                    }
                    null -> {
                        // While idle on the control socket, check whether staged
                        // video has decoded frames and ACK the host cutover.
                        session?.pollVideoCutoverReady()
                    }
                    else -> Unit
                }
            }
        }
    }

    /**
     * Single teardown path for control/heartbeat/input death and SessionEnded.
     * Safe to call from multiple loops — only the first caller wins.
     */
    private fun failPlaySession(
        message: String,
        sendLeave: Boolean,
        reconnectHint: Boolean = true,
    ) {
        if (session == null && !_state.value.playing) return
        val gameId = _state.value.games.selected?.id
        endSession(sendLeave = sendLeave)
        _state.update {
            it.copy(
                playing = false,
                section = NavSection.Games,
                status = message,
                games = it.games.copy(
                    reconnectHintGameId = if (reconnectHint) gameId else null,
                ),
                stream = it.stream.copy(mediaHint = ""),
                gameOptions = it.gameOptions.copy(
                    playlistDiscs = emptyList(),
                    discIndex = 0,
                    discStatus = "",
                    linkCapable = false,
                    linkPeerDraft = "",
                    linkStatus = "",
                    linkStatusKind = null,
                ),
                session = it.session.copy(videoPlayer = null, softKeyboard = null),
            )
        }
    }

    private fun refreshControlsSyncReady() {
        val ready = profileUsernameOrNull() != null &&
            (
                (lobbyPresence?.isConnected() == true) ||
                    (_state.value.playing && session != null)
                )
        updateControls { copy(syncReady = ready) }
    }

    private fun clearLobbyPresence() {
        val held = lobbyPresence
        lobbyPresence = null
        if (held != null) {
            runOffMain {
                runCatching { held.close() }
            }
        }
        refreshControlsSyncReady()
    }

    /**
     * Tear down the play session.
     *
     * [sendLeave] true (Leave button): send ClientSessionLeave on IO so the host
     * ends the seat immediately. false (TCP already dead / SessionEnded): skip
     * leave so a network drop keeps the configured reconnect hold.
     *
     * [waitMs] > 0 waits for teardown (ViewModel onCleared). Leave/UI paths must
     * not block the main thread — runBlocking + MediaCodec.release used to kill
     * the process, so the host never saw ClientSessionLeave.
     */
    private fun endSession(sendLeave: Boolean = true, waitMs: Long = 0L) {
        menuDrawerOpen = false
        lastSentMenuPause = null
        resetAvStallState()
        clearRemotedKeys()
        resetFastForwardSendState()
        val active = session
        session = null
        controlJob?.cancel()
        controlJob = null
        inputJob?.cancel()
        inputJob = null
        heartbeatJob?.cancel()
        heartbeatJob = null
        if (active == null) {
            latestPad = ControllerState()
            refreshControlsSyncReady()
            return
        }
        val work = {
            teardownSessionIo(active, sendLeave)
        }
        if (waitMs > 0L) {
            val thread = Thread(work, "as-session-leave")
            thread.isDaemon = true
            thread.start()
            thread.join(waitMs)
        } else {
            runOffMain(work)
        }
        latestPad = ControllerState()
        refreshControlsSyncReady()
    }

    private fun teardownSessionIo(active: JoinedPlaySession, sendLeave: Boolean) {
        if (sendLeave) {
            val ok = runCatching { active.leave() }
                .onFailure {
                    ClientFileLog.append(
                        "ClientSessionLeave failed: ${it.javaClass.simpleName}: ${it.message}",
                    )
                }
                .getOrDefault(false)
            if (ok) {
                try {
                    Thread.sleep(120)
                } catch (_: InterruptedException) {
                }
            }
        }
        runCatching { active.closeAfterLeave() }
    }

    private fun runOffMain(block: () -> Unit) {
        if (Looper.myLooper() == Looper.getMainLooper()) {
            viewModelScope.launch(Dispatchers.IO) { block() }
        } else {
            block()
        }
    }

    private fun endSessionLocked() {
        endSession(sendLeave = true)
    }

    override fun onCleared() {
        inputManager?.unregisterInputDeviceListener(inputDeviceListener)
        discoveryJob?.cancel()
        discoveryJob = null
        artJob?.cancel()
        artJob = null
        pairListenSession?.close()
        pairListenSession = null
        endSession(sendLeave = true, waitMs = 700)
        SessionKeepAliveService.stop(getApplication())
        // Only undoes what a VPN type set up. A tunnel left on would keep the home
        // network's addresses away from Wi-Fi.
        hostConnection.release()
        super.onCleared()
    }

    companion object {
        const val RECENT_GROUP = RECENTS_GROUP

        /** DEL as a character, which no field should ever receive as text. */
        private const val DELETE_CHAR = 127
        /** Local join placeholder — never used for SQL persistence or host sync. */
        const val PLACEHOLDER_USERNAME = "android"

        fun isProfileUsername(name: String): Boolean {
            val trimmed = name.trim()
            return trimmed.isNotEmpty() &&
                !trimmed.equals(PLACEHOLDER_USERNAME, ignoreCase = true)
        }

        private const val PREFS_NAME = "archstreamer_client"
        private const val KEY_HOST = "host"
        private const val KEY_ALT_HOST = "alt_host"
        private const val KEY_CONTROL_PORT = "control_port"
        private const val KEY_INPUT_PORT = "input_port"
        private const val KEY_USERNAME = "username"
        private const val KEY_STREAM_QUALITY = "stream_quality"
        private const val KEY_STREAM_BITRATE = "stream_bitrate"
        private const val KEY_STREAM_SIZE = "stream_size"
        private const val KEY_STREAM_FEEL = "stream_feel"
        private const val KEY_DISCOVERY_SEEDS = "discovery_seeds"
        private const val KEY_LOG_SESSIONS = "log_sessions"
        private const val KEY_LOG_CONTROLS = "log_controls"
        private const val KEY_LOG_CONNECTIONS = "log_connections"
        private const val KEY_USE_PHYSICAL = "use_physical_controller"
        private const val KEY_USE_KEYBOARD = "use_keyboard"

        /** Profile names a host has accepted with their password. */
        private const val KEY_CONFIRMED_USERS = "confirmed_usernames"
        private const val KEY_TYPED_ROWS_PRUNED = "controls_typed_rows_pruned"
        private const val KEY_REMOTE_SSH_HOST = "remote_ssh_host"
        private const val KEY_REMOTE_SSH_USER = "remote_ssh_user"
        private const val KEY_REMOTE_SSH_PORT = "remote_ssh_port"
        private const val KEY_REMOTE_DIRECTORY = "remote_directory"
        private const val KEY_REMOTE_ROM_ROOT = "remote_rom_root"
        private const val KEY_REMOTE_HOST_CONFIG = "remote_host_config"
        private const val KEY_REMOTE_BINARY = "remote_binary"
        private const val KEY_REMOTE_START_SCRIPT = "remote_start_script"
        private const val KEY_REMOTE_GPU = "remote_gpu"
        private const val KEY_REMOTE_EXTRA_ARGS = "remote_extra_args"
        private const val KEY_REMOTE_BASE_CONTROL = "remote_base_control"
        private const val KEY_REMOTE_BASE_INPUT = "remote_base_input"
        private const val KEY_REMOTE_TRACKED_CONTROL = "remote_tracked_control"
        private const val KEY_RECENT_PREFIX = "recent_games_"
        /** Pre-username Recents key prefix (migrated on first read for a profile). */
        private const val KEY_RECENT_LEGACY_PREFIX = "recent_games_"
        private const val MAX_DISCOVERY_SEEDS = 6
        private const val SECRET_SAVE_DELAY_MS = 400L
        private const val SWITCH_CLOSE_MS = 300L
        private const val MAX_RECENT_GAMES = 8
        /** Wait for drawer settle; coalesce flash Open→Closed before poking the host. */
        private const val MENU_PAUSE_DEBOUNCE_MS = 250L
        /** Let a newly attached editor surface paint one live frame before pausing. */
        private const val OVERLAY_EDIT_PAUSE_DELAY_MS = 500L
        /** Hat axis magnitude that counts as a D-pad press while navigating menus. */
        private const val HAT_EDGE = 0.5f
        /** Ignore FF button bounce before rate-limit clock. */
        private const val FF_COALESCE_MS = 120L
        /** Ignore brief L2/R2/Space release blips before sending FF Off. */
        private const val FF_HOLD_RELEASE_DEBOUNCE_MS = 200L
        /** Max one FF EmulatorControl edge per second (Ryujinx F1 cycle). */
        private const val FF_MIN_INTERVAL_MS = 1_000L
        /** Match desktop client_app A/V resync cooldown. */
        private const val AV_RESYNC_MIN_INTERVAL_MS = 15_000L
        /** Desktop: ≥3 consecutive zero-frame heartbeats arms audio realign. */
        private const val AV_STALL_ZERO_FRAME_HEARTBEATS = 3

        private fun normalizeRemoteHostConfig(value: String): String {
            val trimmed = value.trim()
            return if (trimmed.contains("/.cache/archstreamer/ArchStreamer.conf")) "" else trimmed
        }

        private fun defaultRemoteGuiSettingsPath(sshUser: String): String {
            val trimmed = sshUser.trim()
            return if (trimmed.isEmpty()) "" else "/home/$trimmed/.config/ArchStreamer/ArchStreamer.conf"
        }
    }

    private fun recentKeyPart(raw: String): String =
        raw.trim().lowercase()
            .replace(Regex("[^a-z0-9._-]+"), "_")
            .ifBlank { "_" }

    /** Profile used for Recents scoping (prefs only — safe during UiState init). */
    private fun recentUsernamePart(): String =
        profileUsernameOrNull()?.let { recentKeyPart(it) } ?: "_nouser"

    private fun recentPrefsKey(username: String, host: String, controlPort: String): String {
        val u = recentKeyPart(username).ifBlank { "_nouser" }
        val h = recentKeyPart(host)
        val p = controlPort.trim().ifBlank { Protocol.DEFAULT_CONTROL_PORT.toString() }
        return "$KEY_RECENT_PREFIX${u}_${h}_$p"
    }

    /** Host+port only — used before Recents were per-user. */
    private fun legacyRecentPrefsKey(host: String, controlPort: String): String {
        val h = host.trim().lowercase()
        val p = controlPort.trim().ifBlank { Protocol.DEFAULT_CONTROL_PORT.toString() }
        return "$KEY_RECENT_LEGACY_PREFIX${h}_$p"
    }

    private fun parseRecentIds(raw: String?): List<String> =
        raw.orEmpty()
            .split(',')
            .map { it.trim() }
            .filter { it.isNotEmpty() }
            .take(MAX_RECENT_GAMES)

    private fun loadRecentGameIds(host: String, controlPort: String): List<String> {
        if (host.isBlank()) return emptyList()
        val user = recentUsernamePart()
        val key = recentPrefsKey(user, host, controlPort)
        val scoped = parseRecentIds(prefs.getString(key, null))
        if (scoped.isNotEmpty()) {
            return scoped
        }
        // One-time migrate from the pre-username host:port list into this profile's key.
        if (user == "_nouser") {
            return emptyList()
        }
        val legacy = parseRecentIds(prefs.getString(legacyRecentPrefsKey(host, controlPort), null))
        if (legacy.isNotEmpty()) {
            prefs.edit().putString(key, legacy.joinToString(",")).apply()
        }
        return legacy
    }

    private fun rememberRecentGame(gameId: String, host: String, controlPort: String): List<String> {
        if (gameId.isBlank() || host.isBlank()) {
            return loadRecentGameIds(host, controlPort)
        }
        val next = loadRecentGameIds(host, controlPort).toMutableList()
        next.remove(gameId)
        next.add(0, gameId)
        val trimmed = next.take(MAX_RECENT_GAMES)
        prefs.edit()
            .putString(
                recentPrefsKey(recentUsernamePart(), host, controlPort),
                trimmed.joinToString(","),
            )
            .apply()
        return trimmed
    }
}
