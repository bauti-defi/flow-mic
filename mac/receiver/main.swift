// espmic receiver: subscribes to the Waveshare device over UDP and plays its
// push-to-talk audio into the hidden "Waveshare Mic Feed" output, which the
// EspMic driver loops back as the "Waveshare Mic" input device.
//
// Apple frameworks only. Packet format must match firmware/main/main.c.

import AudioToolbox
import CoreAudio
import CoreGraphics
import CryptoKit
import Foundation
import Network
import os

let feedDeviceUID = "EspMic_2_UID"
let deviceHost = ProcessInfo.processInfo.environment["ESPMIC_HOST"] ?? "espmic.local"
let devicePort: UInt16 = 47800
let sampleRate = 48000.0

enum PacketType: UInt8 { case subscribe = 1, ack = 2, audio = 3 }
let flagStart: UInt8 = 1 << 0
let flagEnd: UInt8 = 1 << 1
let flagCharging: UInt8 = 1 << 2
let flagHandsFree: UInt8 = 1 << 3
let headerSize = 12

// Protocol v2 (must match firmware/main/main.c). Every accepted packet is authenticated;
// anything with the wrong size, version, tag or sequence is dropped.
let protoVersion: UInt8 = 2
let clientNonceSize = 16
let deviceNonceSize = 16
let ackPacketSize = 12 + deviceNonceSize + 16
let audioPlainSize = 960
let audioPacketSize = 12 + audioPlainSize + 16
let sessionInfo = Data("espmic v2 session".utf8)

let secretsDir = ProcessInfo.processInfo.environment["ESPMIC_SECRETS_DIR"] ?? (NSHomeDirectory() + "/.config/espmic")

/// The 32-byte pre-shared key: ESPMIC_PSK=<64 hex> or $ESPMIC_SECRETS_DIR/psk.
func loadPSK() -> Data? {
    var hex = ProcessInfo.processInfo.environment["ESPMIC_PSK"]
    if hex == nil {
        hex = try? String(contentsOfFile: secretsDir + "/psk", encoding: .utf8)
    }
    guard let h = hex?.trimmingCharacters(in: .whitespacesAndNewlines), h.count == 64 else { return nil }
    var out = Data(capacity: 32)
    var i = h.startIndex
    while i < h.endIndex {
        let j = h.index(i, offsetBy: 2)
        guard let b = UInt8(h[i..<j], radix: 16) else { return nil }
        out.append(b)
        i = j
    }
    return out
}

/// Wrap-safe "seq is newer than last" check (rejects duplicates, replays and stale packets).
func seqNewer(_ seq: UInt32, than last: UInt32) -> Bool {
    let d = seq &- last
    return d != 0 && d < 0x8000_0000
}

/// 12-byte GCM IV: stream prefix, 2 zeros, uint64 LE seq (matches firmware gcm_iv).
func gcmIV(_ a: UInt8, _ b: UInt8, _ seq: UInt32) -> Data {
    var iv = Data([a, b, 0, 0])
    withUnsafeBytes(of: seq.littleEndian) { iv.append(contentsOf: $0) }
    iv.append(contentsOf: [0, 0, 0, 0])
    return iv
}

func log(_ message: String) {
    let ts = Date().formatted(.iso8601.time(includingFractionalSeconds: true))
    FileHandle.standardError.write("\(ts) \(message)\n".data(using: .utf8)!)
}

// MARK: - Jitter buffer (network thread writes, render thread reads)

final class JitterBuffer: @unchecked Sendable {
    private let capacity = 48000  // 1 s
    private let prefill = 2880    // 60 ms before playback starts (Wi-Fi jitter headroom)
    private let maxFill = 9600    // 200 ms; above this, drop backlog to bound latency
    private let storage: UnsafeMutablePointer<Int16>
    private let lock: UnsafeMutablePointer<os_unfair_lock>
    private var readIndex = 0
    private var count = 0
    private var playing = false
    private(set) var underruns = 0

    init() {
        storage = .allocate(capacity: capacity)
        storage.initialize(repeating: 0, count: capacity)
        lock = .allocate(capacity: 1)
        lock.initialize(to: os_unfair_lock())
    }

    func reset() {
        os_unfair_lock_lock(lock)
        count = 0
        playing = false
        underruns = 0
        os_unfair_lock_unlock(lock)
    }

    func push(_ data: UnsafeRawBufferPointer) {
        let n = data.count / 2
        os_unfair_lock_lock(lock)
        var write = (readIndex + count) % capacity
        for i in 0..<n {
            storage[write] = Int16(littleEndian: data.loadUnaligned(fromByteOffset: i * 2, as: Int16.self))
            write = (write + 1) % capacity
        }
        count = min(count + n, capacity)
        if count > maxFill {
            let drop = count - prefill
            readIndex = (readIndex + drop) % capacity
            count -= drop
        }
        os_unfair_lock_unlock(lock)
    }

    /// End of talk: play out whatever is buffered even if below prefill.
    /// Returns how long the buffered audio takes to play.
    func drain() -> TimeInterval {
        os_unfair_lock_lock(lock)
        if count > 0 { playing = true }
        let seconds = Double(count) / sampleRate
        os_unfair_lock_unlock(lock)
        return seconds
    }

    func pull(into out: UnsafeMutablePointer<Float32>, frames: Int) {
        os_unfair_lock_lock(lock)
        if !playing && count >= prefill { playing = true }
        var i = 0
        if playing {
            while i < frames && count > 0 {
                out[i] = Float32(storage[readIndex]) / 32768
                readIndex = (readIndex + 1) % capacity
                count -= 1
                i += 1
            }
            if i < frames {
                playing = false
                underruns += 1
            }
        }
        os_unfair_lock_unlock(lock)
        while i < frames {
            out[i] = 0
            i += 1
        }
    }
}

// MARK: - Core Audio output into the hidden feed device

func deviceID(forUID uid: String) -> AudioDeviceID? {
    var address = AudioObjectPropertyAddress(
        mSelector: kAudioHardwarePropertyTranslateUIDToDevice,
        mScope: kAudioObjectPropertyScopeGlobal,
        mElement: kAudioObjectPropertyElementMain)
    var cfUID = uid as CFString
    var device = AudioDeviceID(kAudioObjectUnknown)
    var size = UInt32(MemoryLayout<AudioDeviceID>.size)
    let status = withUnsafePointer(to: &cfUID) {
        AudioObjectGetPropertyData(
            AudioObjectID(kAudioObjectSystemObject), &address,
            UInt32(MemoryLayout<CFString>.size), $0, &size, &device)
    }
    return status == noErr && device != kAudioObjectUnknown ? device : nil
}

func check(_ status: OSStatus, _ what: String) {
    if status != noErr {
        log("fatal: \(what) failed (OSStatus \(status))")
        exit(1)
    }
}

let renderCallback: AURenderCallback = { refCon, _, _, _, frames, ioData in
    let jitter = Unmanaged<JitterBuffer>.fromOpaque(refCon).takeUnretainedValue()
    guard let ioData else { return noErr }
    let buffers = UnsafeMutableAudioBufferListPointer(ioData)
    for buffer in buffers {
        guard let data = buffer.mData else { continue }
        jitter.pull(into: data.assumingMemoryBound(to: Float32.self), frames: Int(frames))
    }
    return noErr
}

func startOutput(device: AudioDeviceID, jitter: JitterBuffer) -> AudioUnit {
    var description = AudioComponentDescription(
        componentType: kAudioUnitType_Output,
        componentSubType: kAudioUnitSubType_HALOutput,
        componentManufacturer: kAudioUnitManufacturer_Apple,
        componentFlags: 0, componentFlagsMask: 0)
    guard let component = AudioComponentFindNext(nil, &description) else {
        log("fatal: HAL output unit unavailable")
        exit(1)
    }
    var unitOrNil: AudioUnit?
    check(AudioComponentInstanceNew(component, &unitOrNil), "AudioComponentInstanceNew")
    let unit = unitOrNil!

    var dev = device
    check(AudioUnitSetProperty(unit, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0,
                               &dev, UInt32(MemoryLayout<AudioDeviceID>.size)), "set output device")

    var format = AudioStreamBasicDescription(
        mSampleRate: sampleRate, mFormatID: kAudioFormatLinearPCM,
        mFormatFlags: kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved,
        mBytesPerPacket: 4, mFramesPerPacket: 1, mBytesPerFrame: 4,
        mChannelsPerFrame: 1, mBitsPerChannel: 32, mReserved: 0)
    check(AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0,
                               &format, UInt32(MemoryLayout<AudioStreamBasicDescription>.size)), "set stream format")

    var callback = AURenderCallbackStruct(
        inputProc: renderCallback,
        inputProcRefCon: Unmanaged.passUnretained(jitter).toOpaque())
    check(AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0,
                               &callback, UInt32(MemoryLayout<AURenderCallbackStruct>.size)), "set render callback")
    check(AudioUnitInitialize(unit), "AudioUnitInitialize")
    check(AudioOutputUnitStart(unit), "AudioOutputUnitStart")
    return unit
}

// MARK: - Dictation hotkey (Wispr Flow push-to-talk)

/// Drives the dictation app's push-to-talk key from the device button.
/// Wispr Flow: hold Fn = dictate while held; double-tap Fn = hands-free until Fn is tapped again.
///   device hold          -> Fn held, released once the buffered audio has played out
///   device double-click  -> Fn double-tap (hands-free); device stop click -> Fn tap
/// Fn is virtual key 63. ESPMIC_PTT_KEY=none disables it. Posting events needs
/// Accessibility permission for the process (or the app that launched it).
/// All methods run on the receiver queue.
final class DictationKey {
    static let fnKeyCode: CGKeyCode = 63
    static let tapGap: TimeInterval = 0.04
    let enabled = ProcessInfo.processInfo.environment["ESPMIC_PTT_KEY"]?.lowercased() != "none"
    private let queue: DispatchQueue
    private(set) var isDown = false
    private(set) var handsFree = false
    private var generation = 0

    var isActive: Bool { isDown || handsFree }

    init(queue: DispatchQueue) {
        self.queue = queue
        guard enabled else { return }
        if !CGPreflightPostEventAccess() {
            log("dictation key: Accessibility permission missing; requesting (System Settings > Privacy & Security > Accessibility)")
            _ = CGRequestPostEventAccess()
        } else {
            post(down: false)  // release a key a previous crash may have left held
        }
    }

    /// Talk started: hold Fn.
    func press() {
        generation += 1
        handsFree = false
        if !isDown { post(down: true) }
    }

    /// The device latched hands-free. Fn is held from the first click, so finish a double-tap.
    func enterHandsFree() {
        guard !handsFree else { return }
        generation += 1
        handsFree = true
        postSequence(isDown ? [false, true, false] : [true, false, true, false])
    }

    /// Talk ended. Stop after `delay` so buffered audio reaches the dictation app; a new talk cancels it.
    func end(after delay: TimeInterval) {
        generation += 1
        let mine = generation
        queue.asyncAfter(deadline: .now() + delay) { [self] in
            if generation == mine { endNow() }
        }
    }

    func endNow() {
        if handsFree {
            handsFree = false
            postSequence(isDown ? [false, true, false] : [true, false])  // one tap stops hands-free
        } else if isDown {
            post(down: false)
        }
    }

    /// Posts key transitions `tapGap` apart without blocking the receiver queue.
    private func postSequence(_ downs: [Bool]) {
        for (i, down) in downs.enumerated() {
            queue.asyncAfter(deadline: .now() + Self.tapGap * Double(i)) { [self] in post(down: down) }
        }
        if let last = downs.last { isDown = last }  // final state, for decisions made meanwhile
    }

    private func post(down: Bool) {
        isDown = down
        guard enabled else { return }
        let source = CGEventSource(stateID: .hidSystemState)
        guard let event = CGEvent(keyboardEventSource: source, virtualKey: Self.fnKeyCode, keyDown: down) else {
            log("dictation key: could not create event")
            return
        }
        event.type = .flagsChanged
        event.flags = down ? .maskSecondaryFn : []
        event.post(tap: .cghidEventTap)
    }
}

// MARK: - Network

final class Receiver: @unchecked Sendable {
    private let queue = DispatchQueue(label: "espmic.net")
    private let jitter: JitterBuffer
    private let dictationKey: DictationKey
    private let psk: Data
    private let pskHMACKey: SymmetricKey
    private let clientNonce: Data
    private var lastAudio = Date.distantPast
    private var connection: NWConnection?
    private var connectionStarted = Date.distantPast
    private var lastHeard = Date.distantPast  // any authenticated packet from the device
    private var subscribeSeq: UInt32 = 0
    private var sessionKey: SymmetricKey?
    private var deviceNonce: Data?
    private var lastAckSeq: UInt32?
    private var lastAudioSeq: UInt32?
    private var rejectedPackets = 0
    private var replayDrops = 0
    private var talkPackets = 0
    private var talkLost = 0
    private var talkStarted = Date()
    private var talkPeak: Int16 = 0
    private var lastStatus = ""
    private var timer: DispatchSourceTimer?

    // Bounds the receiver enforces on an untrusted device (env-overridable for tests).
    let holdCap: TimeInterval = Double(ProcessInfo.processInfo.environment["ESPMIC_HOLD_CAP_S"] ?? "") ?? 120
    let handsFreeCap: TimeInterval = Double(ProcessInfo.processInfo.environment["ESPMIC_HANDSFREE_CAP_S"] ?? "") ?? 600
    let startLimit: Int = Int(ProcessInfo.processInfo.environment["ESPMIC_START_LIMIT"] ?? "") ?? 20
    private var talkActive = false
    private var holdStarted = Date.distantPast
    private var handsFreeStarted = Date.distantPast
    private var holdCapped = false
    private var handsFreeCapped = false
    private var talkRejected = false
    private var startTimes: [Date] = []

    init(jitter: JitterBuffer, psk: Data, clientNonce: Data) {
        self.jitter = jitter
        self.dictationKey = DictationKey(queue: queue)
        self.psk = psk
        self.pskHMACKey = SymmetricKey(data: psk)
        self.clientNonce = clientNonce
    }

    var dictationKeyEnabled: Bool { dictationKey.enabled }

    func start() {
        let timer = DispatchSource.makeTimerSource(queue: queue)
        timer.schedule(deadline: .now(), repeating: 0.5)
        timer.setEventHandler { [weak self] in self?.tick() }
        timer.resume()
        self.timer = timer
    }

    /// Release the dictation key (shutdown path). Runs on the receiver queue.
    func stop(then done: @escaping () -> Void) {
        queue.async { [self] in
            dictationKey.endNow()
            queue.asyncAfter(deadline: .now() + DictationKey.tapGap * 4, execute: done)
        }
    }

    private func tick() {
        let now = Date()
        // Hard caps, enforced here regardless of what the device claims.
        if dictationKey.handsFree && !handsFreeCapped && now.timeIntervalSince(handsFreeStarted) > handsFreeCap {
            handsFreeCapped = true
            log("hands-free cap (\(Int(handsFreeCap))s): releasing key")
            dictationKey.endNow()
        }
        if dictationKey.isDown && !holdCapped && talkActive && now.timeIntervalSince(holdStarted) > holdCap {
            holdCapped = true
            log("hold cap (\(Int(holdCap))s): releasing key")
            dictationKey.endNow()
        }
        // Device vanished mid-talk (reboot, out of range): never leave the key held.
        if dictationKey.isActive && now.timeIntervalSince(lastAudio) > 1.5 {
            log("talk aborted: no audio for 1.5s")
            dictationKey.endNow()
            talkActive = false
        }
        if rejectedPackets > 0 {
            log("rejected \(rejectedPackets) unauthenticated/invalid packet(s)")
            rejectedPackets = 0
        }
        if replayDrops > 0 {
            log("dropped \(replayDrops) replayed/out-of-order audio packet(s)")
            replayDrops = 0
        }
        // Re-resolve espmic.local if the device went quiet (reboot, new DHCP lease).
        if connection == nil || (now.timeIntervalSince(lastHeard) > 5 && now.timeIntervalSince(connectionStarted) > 5) {
            if connection != nil { log("device silent for 5s; re-resolving \(deviceHost)") }
            connect()
        }
        sendSubscribe()
    }

    private func allowStart(at now: Date) -> Bool {
        startTimes.removeAll { now.timeIntervalSince($0) > 60 }
        guard startTimes.count < startLimit else { return false }
        startTimes.append(now)
        return true
    }

    private func sessionKey(forDeviceNonce dn: Data) -> SymmetricKey {
        HKDF<SHA256>.deriveKey(inputKeyMaterial: SymmetricKey(data: psk),
                               salt: clientNonce + dn, info: sessionInfo, outputByteCount: 32)
    }

    private func noteHeard() {
        let now = Date()
        if now.timeIntervalSince(lastHeard) > 5 { log("device connected") }
        lastHeard = now
    }

    private func connect() {
        connection?.cancel()
        let conn = NWConnection(host: .init(deviceHost), port: .init(rawValue: devicePort)!, using: .udp)
        conn.stateUpdateHandler = { state in
            switch state {
            case .failed(let error), .waiting(let error): log("connection \(state): \(error)")
            default: break
            }
        }
        conn.start(queue: queue)
        connection = conn
        connectionStarted = Date()
        receive(on: conn)
    }

    private func sendSubscribe() {
        guard let connection, connection.state == .ready else { return }  // queued sends would just be cancelled
        let seq = subscribeSeq
        subscribeSeq &+= 1
        var header = Data("EMIC".utf8)
        header.append(contentsOf: [protoVersion, PacketType.subscribe.rawValue, 0, 0])
        withUnsafeBytes(of: seq.littleEndian) { header.append(contentsOf: $0) }
        var macInput = Data("ESPMSUB".utf8)
        macInput.append(header)
        macInput.append(clientNonce)
        let mac = Data(HMAC<SHA256>.authenticationCode(for: macInput, using: pskHMACKey))
        var packet = header
        packet.append(clientNonce)
        packet.append(mac)
        connection.send(content: packet, completion: .contentProcessed { error in
            if let error {
                if case .posix(let code) = error, code == .ECANCELED { return }
                log("send failed: \(error)")
            }
        })
    }

    private func receive(on conn: NWConnection) {
        conn.receiveMessage { [weak self] data, _, _, error in
            guard let self, conn === self.connection else { return }
            if let data { self.handle(data) }
            if error == nil { self.receive(on: conn) }
        }
    }

    private func handle(_ data: Data) {
        let base = data.startIndex
        guard data.count >= headerSize, data.prefix(4) == Data("EMIC".utf8),
              data[base + 4] == protoVersion,
              let type = PacketType(rawValue: data[base + 5]) else { return }
        let flags = data[base + 6]
        let battery = data[base + 7]
        let seq = data.withUnsafeBytes { UInt32(littleEndian: $0.loadUnaligned(fromByteOffset: 8, as: UInt32.self)) }
        let header = Data(data.prefix(headerSize))

        switch type {
        case .ack:
            guard data.count == ackPacketSize else {
                rejectedPackets += 1
                return
            }
            let dn = Data(data[(base + 12)..<(base + 28)])
            let tag = Data(data[(base + 28)..<(base + 44)])
            let key = sessionKey(forDeviceNonce: dn)
            guard let nonce = try? AES.GCM.Nonce(data: gcmIV(UInt8(ascii: "A"), UInt8(ascii: "C"), seq)),
                  let box = try? AES.GCM.SealedBox(nonce: nonce, ciphertext: Data(), tag: tag),
                  (try? AES.GCM.open(box, using: key, authenticating: header + dn)) != nil else {
                rejectedPackets += 1
                return
            }
            if dn == deviceNonce, let last = lastAckSeq, !seqNewer(seq, than: last) { return }
            let firstSession = sessionKey == nil || deviceNonce != dn
            sessionKey = key
            deviceNonce = dn
            lastAckSeq = seq
            if firstSession {
                log("session authenticated")
                // New device boot/session: its audio sequence restarts at 0, and an old
                // talk belongs to the previous session.
                lastAudioSeq = nil
                if talkActive || dictationKey.isActive {
                    dictationKey.endNow()
                    talkActive = false
                }
                jitter.reset()
            }
            noteHeard()
            let status = "battery \(battery == 255 ? "?" : "\(battery)%")\(flags & flagCharging != 0 ? " (charging)" : "")"
            if status != lastStatus {
                log(status)
                lastStatus = status
            }
        case .audio:
            guard data.count == audioPacketSize, let key = sessionKey else {
                rejectedPackets += 1
                return
            }
            let plainStart = base + 12
            let plainEnd = plainStart + audioPlainSize
            let ciphertext = Data(data[plainStart..<plainEnd])
            let tag = Data(data[plainEnd..<(plainEnd + 16)])
            guard let nonce = try? AES.GCM.Nonce(data: gcmIV(UInt8(ascii: "A"), UInt8(ascii: "U"), seq)),
                  let box = try? AES.GCM.SealedBox(nonce: nonce, ciphertext: ciphertext, tag: tag),
                  let plain = try? AES.GCM.open(box, using: key, authenticating: header) else {
                rejectedPackets += 1
                return
            }
            // Replay protection: strictly increasing sequence within a session.
            if let last = lastAudioSeq {
                guard seqNewer(seq, than: last) else {
                    replayDrops += 1
                    return
                }
                talkLost += Int(seq &- last) - 1
            }
            lastAudioSeq = seq
            noteHeard()
            let now = Date()

            if flags & flagStart != 0 {
                if talkActive {
                    log("talk restart without end")
                    dictationKey.endNow()
                }
                jitter.reset()
                talkPackets = 0
                talkLost = 0
                talkStarted = now
                talkPeak = 0
                talkActive = true
                holdCapped = false
                handsFreeCapped = false
                handsFreeStarted = .distantPast
                if allowStart(at: now) {
                    talkRejected = false
                    holdStarted = now
                    dictationKey.press()
                    log("talk start")
                } else {
                    talkRejected = true
                    log("talk rate limited (\(startLimit)/min): ignoring start")
                }
            }
            lastAudio = now
            if flags & flagHandsFree != 0 && flags & flagEnd == 0 && !talkRejected && !handsFreeCapped {
                if !dictationKey.handsFree {
                    dictationKey.enterHandsFree()
                    handsFreeStarted = now
                    log("hands-free on")
                }
            }
            talkPackets += 1
            plain.withUnsafeBytes { raw in
                for i in stride(from: 0, to: raw.count - 1, by: 2) {
                    let s = Int16(littleEndian: raw.loadUnaligned(fromByteOffset: i, as: Int16.self))
                    talkPeak = max(talkPeak, s == .min ? .max : abs(s))
                }
                jitter.push(raw)
            }
            if flags & flagEnd != 0 {
                if !talkRejected {
                    if holdCapped || handsFreeCapped { dictationKey.endNow() }
                    else { dictationKey.end(after: jitter.drain() + 0.3) }
                }
                talkActive = false
                talkRejected = false
                holdCapped = false
                handsFreeCapped = false
                handsFreeStarted = .distantPast
                let secs = now.timeIntervalSince(talkStarted)
                let peakDB = 20 * log10(max(Double(talkPeak), 1) / 32768)
                log(String(format: "talk end: %.1fs, %d packets, %d lost, %d underruns, peak %.1f dBFS",
                           secs, talkPackets, talkLost, jitter.underruns, peakDB))
            }
        case .subscribe:
            break
        }
    }
}

// MARK: - main

guard let feed = deviceID(forUID: feedDeviceUID) else {
    log("fatal: virtual device \(feedDeviceUID) not found; install mac/driver first")
    exit(1)
}
guard let psk = loadPSK() else {
    log("fatal: no pre-shared key; run scripts/setup-wifi.sh (expected \(secretsDir)/psk)")
    exit(1)
}
let clientNonce = Data((0..<clientNonceSize).map { _ in UInt8.random(in: 0...255) })
let jitter = JitterBuffer()
let outputUnit = startOutput(device: feed, jitter: jitter)
let receiver = Receiver(jitter: jitter, psk: psk, clientNonce: clientNonce)
receiver.start()

// Release a held dictation key before exiting on SIGINT/SIGTERM.
var signalSources: [DispatchSourceSignal] = []
for sig in [SIGINT, SIGTERM] {
    signal(sig, SIG_IGN)
    let source = DispatchSource.makeSignalSource(signal: sig, queue: .main)
    source.setEventHandler { receiver.stop { exit(0) } }
    source.resume()
    signalSources.append(source)
}
log("espmic receiver running; subscribing to \(deviceHost):\(devicePort) (protocol v2, authenticated); dictation key \(receiver.dictationKeyEnabled ? "Fn" : "off")")
dispatchMain()
