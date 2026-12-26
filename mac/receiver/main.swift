// flowmic receiver: subscribes to the Waveshare device over UDP and plays its
// push-to-talk audio into the hidden "Flow Mic Feed" output, which the
// FlowMic driver loops back as the "Flow Mic" input device.
//
// Apple frameworks only. Packet format must match firmware/main/main.c.

import AudioToolbox
import CoreAudio
import CoreGraphics
import CryptoKit
import Darwin
import Foundation
import Network
import os

let feedDeviceUID = "FlowMic_2_UID"
let inputDeviceUID = "FlowMic_UID"
let deviceHost = ProcessInfo.processInfo.environment["FLOWMIC_HOST"] ?? "flowmic.local"
let devicePort: UInt16 = 47800
let sampleRate = 48000.0

enum PacketType: UInt8 { case subscribe = 1, ack = 2, audio = 3, enter = 4, cancel = 5 }
let flagStart: UInt8 = 1 << 0
let flagEnd: UInt8 = 1 << 1
let flagCharging: UInt8 = 1 << 2
let flagHandsFree: UInt8 = 1 << 3
let headerSize = 12

// Protocol v4 (must match firmware/main/main.c and docs/protocol-v4.md). Every accepted packet
// is authenticated; anything with the wrong size, version, nonce, tag, signature, pin or
// sequence is dropped. Mutual pinned P-256 identities authenticate ephemeral ECDH keys; the
// device holds no computer secret and captured sessions are not decryptable from long-term keys.
let protoVersion: UInt8 = 4
let clientNonceSize = 16
let deviceNonceSize = 16
let macKeySize = 32
let pubKeySize = 65
let sigFieldSize = 72
let subscribePacketSize = 12 + clientNonceSize + pubKeySize + pubKeySize + sigFieldSize  // 230
let ackPacketSize = 12 + clientNonceSize + deviceNonceSize + pubKeySize + pubKeySize + sigFieldSize + 16  // 262
let ackAADSize = ackPacketSize - 16  // 246
let audioPlainSize = 960
let audioPacketSize = 12 + audioPlainSize + 16
let enterPacketSize = 12 + 16  // header || GCM tag over empty plaintext
let cancelPacketSize = 12 + 16  // header || GCM tag over empty plaintext
let sessionInfo = Data("flowmic v4 session".utf8)

let secretsDir = ProcessInfo.processInfo.environment["FLOWMIC_SECRETS_DIR"] ?? (NSHomeDirectory() + "/.config/flowmic")
let inputRestorePath = secretsDir + "/input_restore_uid"

func fingerprint(_ pub: Data) -> String {
    SHA256.hash(data: pub).prefix(8).map { String(format: "%02x", $0) }.joined()
}

/// Constant-time equality for public keys.
func constantTimeEqual(_ a: Data, _ b: Data) -> Bool {
    guard a.count == b.count else { return false }
    var diff: UInt8 = 0
    for (x, y) in zip(a, b) { diff |= x ^ y }
    return diff == 0
}

// P-256 group order n and n/2 (big-endian). ECDSA signatures are normalized to low-S before
// encoding so the DER length plus the 1-byte length prefix always fits the 72-byte `sig` field.
let p256Order = Data([
    0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xbc, 0xe6, 0xfa, 0xad, 0xa7, 0x17, 0x9e, 0x84, 0xf3, 0xb9, 0xca, 0xc2, 0xfc, 0x63, 0x25, 0x51,
])
let p256HalfOrder = Data([
    0x7f, 0xff, 0xff, 0xff, 0x80, 0x00, 0x00, 0x00, 0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xde, 0x73, 0x7d, 0x56, 0xd3, 0x8b, 0xcf, 0x42, 0x79, 0xdc, 0xe5, 0x61, 0x7e, 0x31, 0x92, 0xa8,
])

func subtractBigEndian(_ a: Data, _ b: Data) -> Data {
    let aa = [UInt8](a), bb = [UInt8](b)
    var out = [UInt8](repeating: 0, count: aa.count)
    var borrow = 0
    for i in stride(from: aa.count - 1, through: 0, by: -1) {
        let diff = Int(aa[i]) - Int(bb[i]) - borrow
        if diff < 0 {
            out[i] = UInt8(diff + 256)
            borrow = 1
        } else {
            out[i] = UInt8(diff)
            borrow = 0
        }
    }
    return Data(out)
}

/// DER encoding of a P-256 ECDSA signature, normalized to low-S (at most 71 bytes).
func lowSDER(_ sig: P256.Signing.ECDSASignature) -> Data {
    let raw = sig.rawRepresentation
    guard raw.count == 64 else { return sig.derRepresentation }
    let s = Data(raw.suffix(32))
    guard !s.lexicographicallyPrecedes(p256HalfOrder) && s != p256HalfOrder else {
        return sig.derRepresentation
    }
    var rawLow = Data(raw.prefix(32))
    rawLow.append(subtractBigEndian(p256Order, s))
    guard let normalized = try? P256.Signing.ECDSASignature(rawRepresentation: rawLow) else {
        return sig.derRepresentation
    }
    return normalized.derRepresentation
}

/// Wire `sig` field: [DER length L][DER bytes][zero padding], 72 bytes total.
func encodeSignatureField(_ sig: P256.Signing.ECDSASignature) -> Data? {
    let der = lowSDER(sig)
    guard !der.isEmpty, der.count <= sigFieldSize - 1 else { return nil }
    var field = Data([UInt8(der.count)])
    field.append(der)
    field.append(Data(count: sigFieldSize - field.count))
    return field
}

func decodeSignatureField(_ field: Data) -> P256.Signing.ECDSASignature? {
    guard field.count == sigFieldSize else { return nil }
    let bytes = [UInt8](field)
    let len = Int(bytes[0])
    guard len >= 1, len <= sigFieldSize - 1 else { return nil }
    guard bytes[(1 + len)...].allSatisfy({ $0 == 0 }) else { return nil }
    return try? P256.Signing.ECDSASignature(derRepresentation: Data(bytes[1..<(1 + len)]))
}

func ensureSecretsDir() -> Bool {
    var isDir: ObjCBool = false
    if FileManager.default.fileExists(atPath: secretsDir, isDirectory: &isDir) { return isDir.boolValue }
    do {
        try FileManager.default.createDirectory(atPath: secretsDir, withIntermediateDirectories: true,
                                                attributes: [.posixPermissions: 0o700])
        return true
    } catch {
        return false
    }
}

private func writeAll(fd: Int32, _ data: Data) -> Bool {
    data.withUnsafeBytes { (buf: UnsafeRawBufferPointer) -> Bool in
        guard let base = buf.baseAddress else { return true }
        var offset = 0
        while offset < buf.count {
            let n = write(fd, base + offset, buf.count - offset)
            if n < 0 {
                if errno == EINTR { continue }
                return false
            }
            if n == 0 { return false }
            offset += n
        }
        return true
    }
}

/// Creates `path` with mode 0600 and writes `data`; fails if the file already exists.
func createSecretFile(_ path: String, _ data: Data) -> Bool {
    let fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0o600)
    guard fd >= 0 else { return false }
    defer { close(fd) }
    return fchmod(fd, 0o600) == 0 && writeAll(fd: fd, data) && fsync(fd) == 0
}

/// Writes `path` with mode 0600 (atomic: temp file in the same directory + rename).
func writeSecretFile(_ path: String, _ data: Data) -> Bool {
    let tmp = path + ".tmp.\(getpid())"
    unlink(tmp)
    guard createSecretFile(tmp, data) else { return false }
    if rename(tmp, path) != 0 {
        unlink(tmp)
        return false
    }
    return true
}

/// Loads `$FLOWMIC_SECRETS_DIR/mac_key` (raw 32-byte P-256 scalar) or generates a new key
/// (mode 0600). Returns nil after logging a fatal error if the file is malformed.
func loadOrCreateMacKey() -> P256.Signing.PrivateKey? {
    let path = secretsDir + "/mac_key"
    if FileManager.default.fileExists(atPath: path) {
        guard let raw = try? Data(contentsOf: URL(fileURLWithPath: path)), raw.count == macKeySize,
              let key = try? P256.Signing.PrivateKey(rawRepresentation: raw) else {
            log("fatal: malformed \(path); expected 32-byte P-256 private key (delete it to create a new identity)")
            return nil
        }
        return key
    }
    guard ensureSecretsDir() else {
        log("fatal: cannot create secrets directory \(secretsDir)")
        return nil
    }
    let key = P256.Signing.PrivateKey()
    if createSecretFile(path, key.rawRepresentation) {
        log("generated computer identity key \(path) (mode 0600)")
        return key
    }
    // Another process may have created the key concurrently: load it instead of overwriting.
    if let raw = try? Data(contentsOf: URL(fileURLWithPath: path)), raw.count == macKeySize,
       let existing = try? P256.Signing.PrivateKey(rawRepresentation: raw) {
        return existing
    }
    log("fatal: cannot write computer identity key \(path)")
    return nil
}

/// Loads the pinned device public key (`$FLOWMIC_SECRETS_DIR/device_pub`, 65 bytes). Absent means
/// this computer has not run scripts/pair-device.sh yet; malformed pin is fatal so we never
/// silently re-pair.
func loadPinnedDevicePub() -> Data? {
    let path = secretsDir + "/device_pub"
    guard FileManager.default.fileExists(atPath: path) else { return nil }
    guard let raw = try? Data(contentsOf: URL(fileURLWithPath: path)), raw.count == pubKeySize,
          raw.first == 0x04, (try? P256.Signing.PublicKey(x963Representation: raw)) != nil else {
        log("fatal: malformed \(path); expected 65-byte P-256 public key (delete it to pair again)")
        exit(1)
    }
    return raw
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

func defaultInputDeviceID() -> AudioDeviceID? {
    var address = AudioObjectPropertyAddress(
        mSelector: kAudioHardwarePropertyDefaultInputDevice,
        mScope: kAudioObjectPropertyScopeGlobal,
        mElement: kAudioObjectPropertyElementMain)
    var device = AudioDeviceID(kAudioObjectUnknown)
    var size = UInt32(MemoryLayout<AudioDeviceID>.size)
    let status = AudioObjectGetPropertyData(
        AudioObjectID(kAudioObjectSystemObject), &address, 0, nil, &size, &device)
    return status == noErr && device != kAudioObjectUnknown ? device : nil
}

func audioDeviceUID(_ device: AudioDeviceID) -> String? {
    var address = AudioObjectPropertyAddress(
        mSelector: kAudioDevicePropertyDeviceUID,
        mScope: kAudioObjectPropertyScopeGlobal,
        mElement: kAudioObjectPropertyElementMain)
    var value: CFString = "" as CFString
    var size = UInt32(MemoryLayout<CFString>.size)
    let status = withUnsafeMutablePointer(to: &value) {
        AudioObjectGetPropertyData(device, &address, 0, nil, &size, $0)
    }
    return status == noErr ? value as String : nil
}

func setDefaultInputDevice(_ device: AudioDeviceID) -> Bool {
    var address = AudioObjectPropertyAddress(
        mSelector: kAudioHardwarePropertyDefaultInputDevice,
        mScope: kAudioObjectPropertyScopeGlobal,
        mElement: kAudioObjectPropertyElementMain)
    var dev = device
    return AudioObjectSetPropertyData(
        AudioObjectID(kAudioObjectSystemObject), &address, 0, nil,
        UInt32(MemoryLayout<AudioDeviceID>.size), &dev) == noErr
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
///   PLUS while recording -> Escape cancels the dictation, then release Fn / hands-free
/// Fn is virtual key 63, Return is 36, Escape is 53. FLOWMIC_PTT_KEY=none disables Fn. Posting events needs
/// Accessibility permission for the process (or the app that launched it).
/// All methods run on the receiver queue.
final class DictationKey {
    static let fnKeyCode: CGKeyCode = 63
    static let returnKeyCode: CGKeyCode = 36
    static let escapeKeyCode: CGKeyCode = 53
    static let tapGap: TimeInterval = 0.04
    let enabled = ProcessInfo.processInfo.environment["FLOWMIC_PTT_KEY"]?.lowercased() != "none"
    private let queue: DispatchQueue
    private(set) var isDown = false
    private(set) var handsFree = false
    private var generation = 0

    var isActive: Bool { isDown || handsFree }

    init(queue: DispatchQueue) {
        self.queue = queue
        if !CGPreflightPostEventAccess() {
            log("dictation key: Accessibility permission missing; requesting (System Settings > Privacy & Security > Accessibility)")
            _ = CGRequestPostEventAccess()
        } else if enabled {
            post(down: false)  // release a key a previous crash may have left held
        }
    }

    /// Device right button: tap Return (submit) on the Mac, independent of the Fn hotkey.
    func tapReturn() {
        guard CGPreflightPostEventAccess() else {
            log("enter key: Accessibility permission missing")
            _ = CGRequestPostEventAccess()
            return
        }
        let source = CGEventSource(stateID: .hidSystemState)
        guard let down = CGEvent(keyboardEventSource: source, virtualKey: Self.returnKeyCode, keyDown: true),
              let up = CGEvent(keyboardEventSource: source, virtualKey: Self.returnKeyCode, keyDown: false) else {
            log("enter key: could not create event")
            return
        }
        down.flags = []  // do not inherit a held Fn modifier
        up.flags = []
        down.post(tap: .cghidEventTap)
        queue.asyncAfter(deadline: .now() + Self.tapGap) { up.post(tap: .cghidEventTap) }
    }

    /// Recording was canceled by the device's right PLUS button: tap Escape (as if clicking
    /// Escape on the computer) while Wispr Flow is still recording, then release Fn / hands-free.
    func tapEscape() {
        guard CGPreflightPostEventAccess() else {
            log("cancel key: Accessibility permission missing")
            _ = CGRequestPostEventAccess()
            return
        }
        let source = CGEventSource(stateID: .hidSystemState)
        guard let down = CGEvent(keyboardEventSource: source, virtualKey: Self.escapeKeyCode, keyDown: true),
              let up = CGEvent(keyboardEventSource: source, virtualKey: Self.escapeKeyCode, keyDown: false) else {
            log("cancel key: could not create event")
            return
        }
        down.flags = []  // do not inherit a held Fn modifier
        up.flags = []
        down.post(tap: .cghidEventTap)
        queue.asyncAfter(deadline: .now() + Self.tapGap) { up.post(tap: .cghidEventTap) }
    }

    func cancelNow() {
        generation += 1
        tapEscape()
        if handsFree {
            handsFree = false
        } else if isDown {
            post(down: false)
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
    private let queue = DispatchQueue(label: "flowmic.net")
    private let jitter: JitterBuffer
    private let dictationKey: DictationKey
    private let clientNonce: Data
    private let macKey: P256.Signing.PrivateKey
    private let macPub: Data
    private let macEphKey: P256.KeyAgreement.PrivateKey
    private let macEphPub: Data
    private let macFingerprint: String
    private var pinnedDevicePub: Data?
    private var unknownDeviceLogged = false
    private var lastAudio = Date.distantPast
    private var connection: NWConnection?
    private var connectionStarted = Date.distantPast
    private var lastHeard = Date.distantPast  // any authenticated packet from the device
    private var lastEnterSeq: UInt32?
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
    let holdCap: TimeInterval = Double(ProcessInfo.processInfo.environment["FLOWMIC_HOLD_CAP_S"] ?? "") ?? 120
    let handsFreeCap: TimeInterval = Double(ProcessInfo.processInfo.environment["FLOWMIC_HANDSFREE_CAP_S"] ?? "") ?? 600
    let startLimit: Int = Int(ProcessInfo.processInfo.environment["FLOWMIC_START_LIMIT"] ?? "") ?? 20
    // Wispr Flow pastes shortly after the Fn key is released; defer Return when a
    // talk session is still active so the submit doesn't land before the paste.
    let enterDelay: TimeInterval = max(0, Double(ProcessInfo.processInfo.environment["FLOWMIC_ENTER_DELAY"] ?? "") ?? 0.4)
    private var returnQueued = false
    private var talkActive = false
    private var lastCancelSeq: UInt32? = nil
    private var holdStarted = Date.distantPast
    private var handsFreeStarted = Date.distantPast
    private var holdCapped = false
    private var handsFreeCapped = false
    private var talkRejected = false
    private var startTimes: [Date] = []
    private var inputSwitchedToFlowMic = false
    private var previousInputUID: String?

    init(jitter: JitterBuffer, clientNonce: Data,
         macKey: P256.Signing.PrivateKey, macPub: Data, pinnedDevicePub: Data?) {
        self.jitter = jitter
        self.dictationKey = DictationKey(queue: queue)
        self.clientNonce = clientNonce
        self.macKey = macKey
        self.macPub = macPub
        let eph = P256.KeyAgreement.PrivateKey()
        self.macEphKey = eph
        self.macEphPub = eph.publicKey.x963Representation
        self.macFingerprint = fingerprint(macPub)
        self.pinnedDevicePub = pinnedDevicePub
    }

    var dictationKeyEnabled: Bool { dictationKey.enabled }

    func start() {
        // Resume ownership of an automatic input switch left by a crashed/restarted process.
        if let saved = loadPreviousInputUID(), let current = defaultInputDeviceID(),
           audioDeviceUID(current) == inputDeviceUID {
            inputSwitchedToFlowMic = true
            previousInputUID = saved
        }
        let timer = DispatchSource.makeTimerSource(queue: queue)
        timer.schedule(deadline: .now(), repeating: 0.5)
        timer.setEventHandler { [weak self] in self?.tick() }
        timer.resume()
        self.timer = timer
    }

    /// Release the dictation key (shutdown path). Runs on the receiver queue.
    func stop(then done: @escaping () -> Void) {
        queue.async { [self] in
            restorePreviousInput()
            dictationKey.endNow()
            queue.asyncAfter(deadline: .now() + DictationKey.tapGap * 4, execute: done)
        }
    }

    private func tick() {
        let now = Date()
        // Hard caps, enforced here regardless of what the device claims.
        if talkActive && dictationKey.handsFree && !handsFreeCapped && now.timeIntervalSince(handsFreeStarted) > handsFreeCap {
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
        } else {
            unknownDeviceLogged = false
        }
        if replayDrops > 0 {
            log("dropped \(replayDrops) replayed/out-of-order audio packet(s)")
            replayDrops = 0
        }
        // Device powered off / out of range: put the Mac's previous default input back.
        if inputSwitchedToFlowMic && now.timeIntervalSince(lastHeard) > 8 {
            restorePreviousInput()
        }
        // Re-resolve flowmic.local if the device went quiet (reboot, new DHCP lease).
        if connection == nil || (now.timeIntervalSince(lastHeard) > 5 && now.timeIntervalSince(connectionStarted) > 5) {
            if connection != nil { log("device silent for 5s; re-resolving \(deviceHost)") }
            connect()
        }
        sendSubscribe()
    }

    /// Posts Return once the dictation key is released, then waits `enterDelay` for the
    /// dictation app to finish pasting. Polls dictationKey.isActive while a session is live.
    private func queueEnterReturn() {
        if returnQueued { return }
        returnQueued = true
        queue.asyncAfter(deadline: .now() + 0.1) { [weak self] in self?.tryQueuedReturn() }
    }

    private func tryQueuedReturn() {
        guard returnQueued else { return }
        if dictationKey.isActive {
            queue.asyncAfter(deadline: .now() + 0.1) { [weak self] in self?.tryQueuedReturn() }
            return
        }
        queue.asyncAfter(deadline: .now() + enterDelay) { [weak self] in
            guard let self, self.returnQueued else { return }
            if self.dictationKey.isActive {
                self.tryQueuedReturn()
                return
            }
            self.returnQueued = false
            self.dictationKey.tapReturn()
            log("enter")
        }
    }

    private func allowStart(at now: Date) -> Bool {
        startTimes.removeAll { now.timeIntervalSince($0) > 60 }
        guard startTimes.count < startLimit else { return false }
        startTimes.append(now)
        return true
    }

    private func sessionKey(forDeviceNonce dn: Data, devEphPub: Data) -> SymmetricKey? {
        guard devEphPub.count == pubKeySize, devEphPub.first == 0x04,
              let devEphKey = try? P256.KeyAgreement.PublicKey(x963Representation: devEphPub),
              let shared = try? macEphKey.sharedSecretFromKeyAgreement(with: devEphKey) else {
            return nil
        }
        let ikm = shared.withUnsafeBytes { Data($0) }
        return HKDF<SHA256>.deriveKey(inputKeyMaterial: SymmetricKey(data: ikm),
                                      salt: clientNonce + dn, info: sessionInfo, outputByteCount: 32)
    }

    private func noteHeard() {
        let now = Date()
        if now.timeIntervalSince(lastHeard) > 5 {
            log("device connected")
            activateFlowMicInput()
        }
        lastHeard = now
    }

    private func loadPreviousInputUID() -> String? {
        guard let data = try? Data(contentsOf: URL(fileURLWithPath: inputRestorePath)),
              let uid = String(data: data, encoding: .utf8), !uid.isEmpty else { return nil }
        return uid
    }

    private func activateFlowMicInput() {
        guard let flowMic = deviceID(forUID: inputDeviceUID),
              let current = defaultInputDeviceID(),
              let currentUID = audioDeviceUID(current) else { return }
        guard current != flowMic else { return }
        previousInputUID = currentUID
        inputSwitchedToFlowMic = true
        if ensureSecretsDir() {
            _ = writeSecretFile(inputRestorePath, Data(currentUID.utf8))
        }
        if setDefaultInputDevice(flowMic) {
            log("system input -> Flow Mic")
        } else {
            log("auto-input: failed to select Flow Mic")
            inputSwitchedToFlowMic = false
            previousInputUID = nil
            unlink(inputRestorePath)
        }
    }

    private func restorePreviousInput() {
        guard inputSwitchedToFlowMic else { return }
        let saved = previousInputUID ?? loadPreviousInputUID()
        inputSwitchedToFlowMic = false
        previousInputUID = nil
        var restored = false
        if let saved, let device = deviceID(forUID: saved), setDefaultInputDevice(device) {
            restored = true
            log("system input restored")
        } else if let builtin = deviceID(forUID: "BuiltInMicrophoneDevice"), setDefaultInputDevice(builtin) {
            restored = true
            log("system input restored (built-in mic)")
        }
        unlink(inputRestorePath)
        if !restored { log("auto-input: could not restore previous input") }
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
        var header = Data("FMIC".utf8)
        header.append(contentsOf: [protoVersion, PacketType.subscribe.rawValue, 0, 0])
        withUnsafeBytes(of: seq.littleEndian) { header.append(contentsOf: $0) }
        // sig_mac over "FMICHELLO4" || header || client_nonce || mac_eph_pub || mac_pub.
        var transcript = Data("FMICHELLO4".utf8)
        transcript.append(header)
        transcript.append(clientNonce)
        transcript.append(macEphPub)
        transcript.append(macPub)
        let sig: P256.Signing.ECDSASignature
        do {
            sig = try macKey.signature(for: transcript)
        } catch {
            log("signing subscribe failed: \(error)")
            return
        }
        guard let sigField = encodeSignatureField(sig) else {
            log("signing subscribe failed: signature does not fit \(sigFieldSize)-byte field")
            return
        }
        var packet = header
        packet.append(clientNonce)
        packet.append(macEphPub)
        packet.append(macPub)
        packet.append(sigField)
        guard packet.count == subscribePacketSize else {
            log("internal error: subscribe packet is \(packet.count) bytes, expected \(subscribePacketSize)")
            return
        }
        connection.send(content: packet, completion: .contentProcessed { [weak self] error in
            if let error {
                if case .posix(let code) = error, code == .ECANCELED { return }
                if case .posix(let code) = error, code == .EADDRNOTAVAIL {
                    log("send failed: address not available; rebuilding connection")
                    self?.connect()
                    return
                }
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
        guard data.count >= headerSize, data.prefix(4) == Data("FMIC".utf8),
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
            let echoedNonce = Data(data[(base + 12)..<(base + 28)])
            guard constantTimeEqual(echoedNonce, clientNonce) else {
                rejectedPackets += 1
                return
            }
            let dn = Data(data[(base + 28)..<(base + 44)])
            let devEphPub = Data(data[(base + 44)..<(base + 109)])
            let devPub = Data(data[(base + 109)..<(base + 174)])
            let sigField = Data(data[(base + 174)..<(base + 246)])
            let tag = Data(data[(base + 246)..<(base + 262)])
            guard let key = sessionKey(forDeviceNonce: dn, devEphPub: devEphPub) else {
                rejectedPackets += 1
                return
            }
            let aad = Data(data[base..<(base + ackAADSize)])
            guard let nonce = try? AES.GCM.Nonce(data: gcmIV(UInt8(ascii: "A"), UInt8(ascii: "C"), seq)),
                  let box = try? AES.GCM.SealedBox(nonce: nonce, ciphertext: Data(), tag: tag),
                  (try? AES.GCM.open(box, using: key, authenticating: aad)) != nil else {
                rejectedPackets += 1
                return
            }
            guard devPub.count == pubKeySize, devPub.first == 0x04,
                  let devKey = try? P256.Signing.PublicKey(x963Representation: devPub),
                  let sig = decodeSignatureField(sigField) else {
                rejectedPackets += 1
                return
            }
            var transcript = Data("FMICACK4".utf8)
            transcript.append(header)
            transcript.append(echoedNonce)
            transcript.append(dn)
            transcript.append(macEphPub)
            transcript.append(devEphPub)
            transcript.append(devPub)
            transcript.append(macPub)
            guard devKey.isValidSignature(sig, for: transcript) else {
                rejectedPackets += 1
                return
            }
            // Pinning is established over trusted USB (scripts/pair-device.sh writes
            // ~/.config/flowmic/device_pub); never TOFU over Wi-Fi.
            guard let pinned = pinnedDevicePub else {
                rejectedPackets += 1
                return
            }
            guard constantTimeEqual(devPub, pinned) else {
                rejectedPackets += 1
                if !unknownDeviceLogged {
                    log("rejected: unknown device \(fingerprint(devPub)) (pinned \(fingerprint(pinned)))")
                    unknownDeviceLogged = true
                }
                return
            }
            // Duplicate ACK guard for the same device_nonce: strictly newer seq required.
            if dn == deviceNonce, let last = lastAckSeq, !seqNewer(seq, than: last) { return }
            let firstSession = sessionKey == nil || deviceNonce != dn
            sessionKey = key
            deviceNonce = dn
            lastAckSeq = seq
            if firstSession {
                log("session authenticated")
                activateFlowMicInput()
                // New device boot/session: its audio sequence restarts at 0, and an old
                // talk belongs to the previous session.
                lastAudioSeq = nil
                lastEnterSeq = nil
                lastCancelSeq = nil
                returnQueued = false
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
                let secs = now.timeIntervalSince(talkStarted)
                let peakDB = 20 * log10(max(Double(talkPeak), 1) / 32768)
                log(String(format: "talk end: %.1fs, %d packets, %d lost, %d underruns, peak %.1f dBFS",
                           secs, talkPackets, talkLost, jitter.underruns, peakDB))
            }
        case .enter:
            guard data.count == enterPacketSize, let key = sessionKey else {
                rejectedPackets += 1
                return
            }
            let tag = Data(data[(base + 12)..<(base + 28)])
            guard let nonce = try? AES.GCM.Nonce(data: gcmIV(UInt8(ascii: "A"), UInt8(ascii: "E"), seq)),
                  let box = try? AES.GCM.SealedBox(nonce: nonce, ciphertext: Data(), tag: tag),
                  (try? AES.GCM.open(box, using: key, authenticating: header)) != nil else {
                rejectedPackets += 1
                return
            }
            if let last = lastEnterSeq {
                guard seqNewer(seq, than: last) else {
                    replayDrops += 1
                    return
                }
            }
            lastEnterSeq = seq
            noteHeard()
            if talkActive {
                // Safety net for an ENTER that raced with a recording: PLUS while recording cancels.
                log("enter during recording -> cancel")
                returnQueued = false
                talkActive = false
                holdCapped = false
                handsFreeCapped = false
                talkRejected = false
                dictationKey.cancelNow()
            } else if dictationKey.isActive {
                log("enter queued (dictation active)")
                queueEnterReturn()
            } else {
                dictationKey.tapReturn()
                log("enter")
            }
        case .cancel:
            guard data.count == cancelPacketSize, let key = sessionKey else {
                rejectedPackets += 1
                return
            }
            let tag = Data(data[(base + 12)..<(base + 28)])
            guard let nonce = try? AES.GCM.Nonce(data: gcmIV(UInt8(ascii: "A"), UInt8(ascii: "X"), seq)),
                  let box = try? AES.GCM.SealedBox(nonce: nonce, ciphertext: Data(), tag: tag),
                  (try? AES.GCM.open(box, using: key, authenticating: header)) != nil else {
                rejectedPackets += 1
                return
            }
            if let last = lastCancelSeq {
                guard seqNewer(seq, than: last) else {
                    replayDrops += 1
                    return
                }
            }
            lastCancelSeq = seq
            noteHeard()
            returnQueued = false
            talkActive = false
            holdCapped = false
            handsFreeCapped = false
            talkRejected = false
            dictationKey.cancelNow()
            log("cancel (Escape)")
        case .subscribe:
            break
        }
    }
}

// MARK: - main

/// Print the computer's P-256 identity public key as 130 hex chars (for scripts/pair-device.sh)
/// after ensuring `$FLOWMIC_SECRETS_DIR/mac_key` exists.
if CommandLine.arguments.contains("--print-mac-pub") {
    guard let key = loadOrCreateMacKey() else { exit(1) }
    let pub = key.publicKey.x963Representation
    guard pub.count == pubKeySize, pub.first == 0x04 else {
        log("fatal: computer identity public key is not a 65-byte uncompressed P-256 point")
        exit(1)
    }
    print(pub.map { String(format: "%02x", $0) }.joined())
    exit(0)
}

guard let feed = deviceID(forUID: feedDeviceUID) else {
    log("fatal: virtual device \(feedDeviceUID) not found; install mac/driver first")
    exit(1)
}
guard let macKey = loadOrCreateMacKey() else {
    exit(1)
}
let macPub = macKey.publicKey.x963Representation
guard macPub.count == pubKeySize, macPub.first == 0x04 else {
    log("fatal: computer identity public key is not a 65-byte uncompressed P-256 point")
    exit(1)
}
let macFingerprint = fingerprint(macPub)
guard let pinnedDevicePub = loadPinnedDevicePub() else {
    log("fatal: no paired device; run ./scripts/pair-device.sh over USB (expected \(secretsDir)/device_pub)")
    exit(1)
}
log("computer identity \(macFingerprint); pinned device \(fingerprint(pinnedDevicePub))")
let clientNonce = Data((0..<clientNonceSize).map { _ in UInt8.random(in: 0...255) })
let jitter = JitterBuffer()
let outputUnit = startOutput(device: feed, jitter: jitter)
let receiver = Receiver(jitter: jitter, clientNonce: clientNonce,
                        macKey: macKey, macPub: macPub, pinnedDevicePub: pinnedDevicePub)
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
log("flowmic receiver running; subscribing to \(deviceHost):\(devicePort) (protocol v4, mutual pinned ECDH + AES-256-GCM); dictation key \(receiver.dictationKeyEnabled ? "Fn" : "off")")
dispatchMain()
