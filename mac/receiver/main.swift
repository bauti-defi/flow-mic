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

struct PairedDevice {
    let id: String
    var host: String
    let pub: Data
    let label: String
}

/// Hostnames are used verbatim as NWConnection host strings; allow DNS/IPv4/IPv6-ish syntax.
func validHost(_ host: String) -> Bool {
    guard !host.isEmpty, host.count <= 253 else { return false }
    for scalar in host.unicodeScalars {
        let v = scalar.value
        let ok = (v >= 48 && v <= 57) || (v >= 65 && v <= 90) || (v >= 97 && v <= 122)
            || v == 46  // .
            || v == 58  // :
            || v == 95  // _
            || v == 45  // -
        if !ok { return false }
    }
    return true
}

func validatedHost(_ host: String, source: String) -> String {
    guard validHost(host) else {
        log("fatal: invalid host \"\(host)\" from \(source); expected 1-253 chars of [A-Za-z0-9.:_-]")
        exit(1)
    }
    return host
}

/// Reads a pinned 65-byte uncompressed P-256 public key. Malformed pins are fatal so we never
/// silently re-pair.
func readPinnedDevicePub(_ path: String) -> Data {
    guard let raw = try? Data(contentsOf: URL(fileURLWithPath: path)), raw.count == pubKeySize,
          raw.first == 0x04, (try? P256.Signing.PublicKey(x963Representation: raw)) != nil else {
        log("fatal: malformed \(path); expected 65-byte P-256 public key (delete it to pair again)")
        exit(1)
    }
    return raw
}

/// Loads all paired devices from `$FLOWMIC_SECRETS_DIR/devices/<id>/device_pub` plus the legacy
/// single-device `$FLOWMIC_SECRETS_DIR/device_pub` (when its key is not already loaded).
func loadPairedDevices() -> [PairedDevice] {
    let fm = FileManager.default
    var devices: [PairedDevice] = []
    let devicesRoot = secretsDir + "/devices"
    var rootIsDir: ObjCBool = false
    if fm.fileExists(atPath: devicesRoot, isDirectory: &rootIsDir), rootIsDir.boolValue {
        let names: [String]
        do {
            names = try fm.contentsOfDirectory(atPath: devicesRoot).sorted()
        } catch {
            log("fatal: cannot list \(devicesRoot): \(error)")
            exit(1)
        }
        for name in names {
            let dir = devicesRoot + "/" + name
            var isDir: ObjCBool = false
            guard fm.fileExists(atPath: dir, isDirectory: &isDir), isDir.boolValue else { continue }
            let pubPath = dir + "/device_pub"
            guard fm.fileExists(atPath: pubPath) else { continue }
            let pub = readPinnedDevicePub(pubPath)
            if devices.contains(where: { constantTimeEqual($0.pub, pub) }) {
                log("ignoring duplicate paired device \(name) (same public key as an earlier device)")
                continue
            }
            let id = fingerprint(pub)
            let hostPath = dir + "/host"
            var host = "flowmic-\(id).local"
            if fm.fileExists(atPath: hostPath) {
                guard let raw = try? Data(contentsOf: URL(fileURLWithPath: hostPath)),
                      let text = String(data: raw, encoding: .utf8) else {
                    log("fatal: cannot read \(hostPath)")
                    exit(1)
                }
                let trimmed = text.trimmingCharacters(in: .whitespacesAndNewlines)
                guard !trimmed.isEmpty else {
                    log("fatal: empty host file \(hostPath)")
                    exit(1)
                }
                host = validatedHost(trimmed, source: hostPath)
            }
            devices.append(PairedDevice(id: id, host: host, pub: pub, label: name.isEmpty ? host : name))
        }
    }

    let legacyPath = secretsDir + "/device_pub"
    var legacyEntry = false
    if fm.fileExists(atPath: legacyPath) {
        let pub = readPinnedDevicePub(legacyPath)
        if !devices.contains(where: { constantTimeEqual($0.pub, pub) }) {
            let host = validatedHost(ProcessInfo.processInfo.environment["FLOWMIC_HOST"] ?? "flowmic.local",
                                     source: legacyPath)
            devices.append(PairedDevice(id: fingerprint(pub), host: host, pub: pub, label: "legacy"))
            legacyEntry = true
        }
    }

    if let envHost = ProcessInfo.processInfo.environment["FLOWMIC_HOST"], !legacyEntry {
        if devices.count == 1 {
            devices[0].host = validatedHost(envHost, source: "FLOWMIC_HOST")
        } else {
            log("warning: ignoring FLOWMIC_HOST: \(devices.count) paired devices are loaded")
        }
    }
    return devices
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

// MARK: - Audio stream + mixer (network thread writes, render thread reads)

/// Per-device PCM ring buffer. `pullAdd` mixes into whatever is already in the output buffer;
/// the shared Mixer owns zeroing and clamping.
final class AudioStream: @unchecked Sendable {
    private let capacity = 48000  // 1 s
    private let prefill = 2880    // 60 ms before playback starts (Wi-Fi jitter headroom)
    private let maxFill = 9600    // 200 ms; above this, drop backlog to bound latency
    private let storage: UnsafeMutablePointer<Int16>
    private let lock: UnsafeMutablePointer<os_unfair_lock>
    private var readIndex = 0
    private var count = 0
    private var playing = false
    private var underruns = 0
    var underrunCount: Int {
        os_unfair_lock_lock(lock)
        defer { os_unfair_lock_unlock(lock) }
        return underruns
    }

    init() {
        storage = .allocate(capacity: capacity)
        storage.initialize(repeating: 0, count: capacity)
        lock = .allocate(capacity: 1)
        lock.initialize(to: os_unfair_lock())
    }

    deinit {
        storage.deinitialize(count: capacity)
        storage.deallocate()
        lock.deinitialize(count: 1)
        lock.deallocate()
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

    /// Adds this stream's samples into `out` without zeroing it.
    func pullAdd(into out: UnsafeMutablePointer<Float32>, frames: Int) {
        os_unfair_lock_lock(lock)
        if !playing && count >= prefill { playing = true }
        if playing {
            var i = 0
            while i < frames && count > 0 {
                out[i] += Float32(storage[readIndex]) / 32768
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
    }
}

/// Mixes up to 8 device streams into the single Flow Mic output. `render` allocates nothing.
final class Mixer: @unchecked Sendable {
    static let maxStreams = 8
    private let lock: UnsafeMutablePointer<os_unfair_lock>
    private var streams: [AudioStream?]

    init() {
        lock = .allocate(capacity: 1)
        lock.initialize(to: os_unfair_lock())
        streams = [AudioStream?](repeating: nil, count: Mixer.maxStreams)
    }

    deinit {
        lock.deinitialize(count: 1)
        lock.deallocate()
    }

    func add(_ stream: AudioStream) -> Bool {
        os_unfair_lock_lock(lock)
        defer { os_unfair_lock_unlock(lock) }
        for i in 0..<streams.count where streams[i] === stream { return true }
        for i in 0..<streams.count where streams[i] == nil {
            streams[i] = stream
            return true
        }
        return false
    }

    func remove(_ stream: AudioStream) {
        os_unfair_lock_lock(lock)
        defer { os_unfair_lock_unlock(lock) }
        for i in 0..<streams.count where streams[i] === stream {
            streams[i] = nil
        }
    }

    func render(into out: UnsafeMutablePointer<Float32>, frames: Int) {
        for i in 0..<frames { out[i] = 0 }
        os_unfair_lock_lock(lock)
        for i in 0..<streams.count {
            if let stream = streams[i] {
                stream.pullAdd(into: out, frames: frames)
            }
        }
        os_unfair_lock_unlock(lock)
        for i in 0..<frames {
            let v = out[i]
            if v > 1 {
                out[i] = 1
            } else if v < -1 {
                out[i] = -1
            }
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
    let mixer = Unmanaged<Mixer>.fromOpaque(refCon).takeUnretainedValue()
    guard let ioData else { return noErr }
    let buffers = UnsafeMutableAudioBufferListPointer(ioData)
    for buffer in buffers {
        guard let data = buffer.mData else { continue }
        mixer.render(into: data.assumingMemoryBound(to: Float32.self), frames: Int(frames))
    }
    return noErr
}

func startOutput(device: AudioDeviceID, mixer: Mixer) -> AudioUnit {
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
        inputProcRefCon: Unmanaged.passUnretained(mixer).toOpaque())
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
        handsFree = false
        if isDown { post(down: false) }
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
        generation += 1
        if handsFree {
            handsFree = false
            postSequence(isDown ? [false, true, false] : [true, false])  // one tap stops hands-free
        } else if isDown {
            post(down: false)
        }
    }

    /// Posts key transitions `tapGap` apart without blocking the receiver queue.
    /// A newer action invalidates pending transitions so they cannot fire after cancel/end/press.
    private func postSequence(_ downs: [Bool]) {
        let seqGeneration = generation
        for (i, down) in downs.enumerated() {
            queue.asyncAfter(deadline: .now() + Self.tapGap * Double(i)) { [self] in
                guard generation == seqGeneration else { return }
                post(down: down)
            }
        }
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

/// Owns the shared mixer, dictation key, input switching and talk coordination for every paired
/// device session. All mutable state is accessed on `queue`. One timer ticks all sessions.
final class ReceiverHub: @unchecked Sendable {
    let queue: DispatchQueue
    let mixer: Mixer
    let dictationKey: DictationKey
    let macKey: P256.Signing.PrivateKey
    let macPub: Data
    let macFingerprint: String
    private(set) var sessions: [Receiver] = []

    // Bounds the receiver enforces on an untrusted device (env-overridable for tests).
    let holdCap: TimeInterval
    let handsFreeCap: TimeInterval
    let startLimit: Int
    // Wispr Flow pastes shortly after the Fn key is released; defer Return when a
    // talk session is still active so the submit doesn't land before the paste.
    let enterDelay: TimeInterval

    private var activeTalkers: [ObjectIdentifier: Receiver] = [:]
    private var activeHandsFree: Set<ObjectIdentifier> = []
    private var holdStarted = Date.distantPast
    private var handsFreeStarted = Date.distantPast
    private var holdCapped = false
    private var handsFreeCapped = false
    private var startTimes: [Date] = []
    private var returnQueued = false
    private var lastHeard = Date.distantPast  // any authenticated packet from any device
    private var inputSwitchedToFlowMic = false
    private var inputAlreadyFlowMic = false
    private var previousInputUID: String?
    private var timer: DispatchSourceTimer?

    init(devices: [PairedDevice], macKey: P256.Signing.PrivateKey, macPub: Data) {
        let q = DispatchQueue(label: "flowmic.net")
        self.queue = q
        self.mixer = Mixer()
        self.dictationKey = DictationKey(queue: q)
        self.macKey = macKey
        self.macPub = macPub
        self.macFingerprint = fingerprint(macPub)
        self.holdCap = Double(ProcessInfo.processInfo.environment["FLOWMIC_HOLD_CAP_S"] ?? "") ?? 120
        self.handsFreeCap = Double(ProcessInfo.processInfo.environment["FLOWMIC_HANDSFREE_CAP_S"] ?? "") ?? 600
        self.startLimit = Int(ProcessInfo.processInfo.environment["FLOWMIC_START_LIMIT"] ?? "") ?? 20
        self.enterDelay = max(0, Double(ProcessInfo.processInfo.environment["FLOWMIC_ENTER_DELAY"] ?? "") ?? 0.4)
        for device in devices {
            let session = Receiver(hub: self, device: device)
            guard mixer.add(session.stream) else {
                log("fatal: more than \(Mixer.maxStreams) paired devices are not supported")
                exit(1)
            }
            sessions.append(session)
        }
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

    /// Release the dictation key and restore input (shutdown path). Runs on the receiver queue.
    func stop(then done: @escaping () -> Void) {
        queue.async { [self] in
            timer?.cancel()
            timer = nil
            restorePreviousInput()
            dictationKey.endNow()
            for session in sessions { session.shutdown() }
            queue.asyncAfter(deadline: .now() + DictationKey.tapGap * 4, execute: done)
        }
    }

    private func tick() {
        let now = Date()
        // Hard caps, enforced here regardless of what the devices claim.
        if !activeTalkers.isEmpty && dictationKey.handsFree && !handsFreeCapped
            && now.timeIntervalSince(handsFreeStarted) > handsFreeCap {
            handsFreeCapped = true
            log("hands-free cap (\(Int(handsFreeCap))s): releasing key")
            dictationKey.endNow()
        }
        if dictationKey.isDown && !holdCapped && !activeTalkers.isEmpty
            && now.timeIntervalSince(holdStarted) > holdCap {
            holdCapped = true
            log("hold cap (\(Int(holdCap))s): releasing key")
            dictationKey.endNow()
        }
        for session in sessions { session.tick(now: now) }
        // Device powered off / out of range: put the Mac's previous default input back and
        // re-evaluate whether Flow Mic is already default when a device reconnects.
        if now.timeIntervalSince(lastHeard) > 8 {
            if inputSwitchedToFlowMic { restorePreviousInput() }
            inputAlreadyFlowMic = false
        }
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

    func allowStart(at now: Date) -> Bool {
        startTimes.removeAll { now.timeIntervalSince($0) > 60 }
        guard startTimes.count < startLimit else { return false }
        startTimes.append(now)
        return true
    }

    /// A session restarted its talk without an end flag. Never cancel another active device;
    /// only release the key if this was the last active talker.
    func talkRestart(session: Receiver) {
        let id = ObjectIdentifier(session)
        let wasActive = activeTalkers.removeValue(forKey: id) != nil
        activeHandsFree.remove(id)
        if wasActive && activeTalkers.isEmpty {
            if dictationKey.isActive { dictationKey.endNow() }
            resetCaps()
        }
    }

    func talkAccepted(session: Receiver, at now: Date) {
        let id = ObjectIdentifier(session)
        let wasEmpty = activeTalkers.isEmpty
        activeTalkers[id] = session
        if wasEmpty {
            holdStarted = now
            handsFreeStarted = .distantPast
            holdCapped = false
            handsFreeCapped = false
            activeHandsFree.removeAll()
            dictationKey.press()
            log("talk start [\(session.device.label)]")
        } else {
            log("talk mixing [\(session.device.label)]: \(activeTalkers.count) active device(s)")
        }
    }

    func noteHandsFree(session: Receiver, at now: Date) {
        let id = ObjectIdentifier(session)
        guard activeTalkers[id] != nil, !session.talkRejected, !handsFreeCapped else { return }
        activeHandsFree.insert(id)
        if !dictationKey.handsFree {
            dictationKey.enterHandsFree()
            handsFreeStarted = now
            log("hands-free on [\(session.device.label)]")
        }
    }

    func talkEnded(session: Receiver, at now: Date) {
        let id = ObjectIdentifier(session)
        let wasActive = activeTalkers.removeValue(forKey: id) != nil
        activeHandsFree.remove(id)
        let secs = now.timeIntervalSince(session.talkStarted)
        let peakDB = 20 * log10(max(Double(session.talkPeak), 1) / 32768)
        let stats = String(format: "%.1fs, %d packets, %d lost, %d underruns, peak %.1f dBFS",
                           secs, session.talkPackets, session.talkLost,
                           session.stream.underrunCount, peakDB)
        log("talk end [\(session.device.label)]: \(stats)")
        if wasActive && activeTalkers.isEmpty {
            if holdCapped || handsFreeCapped {
                dictationKey.endNow()
            } else {
                var drainSeconds: TimeInterval = 0
                for s in sessions { drainSeconds = max(drainSeconds, s.stream.drain()) }
                dictationKey.end(after: drainSeconds + 0.3)
            }
            activeHandsFree.removeAll()
            resetCaps()
        }
    }

    /// A session stopped sending audio mid-talk (reboot, out of range): detach only that
    /// session; keep the key for other active talkers.
    func sessionAudioTimedOut(_ session: Receiver) {
        let id = ObjectIdentifier(session)
        let wasActive = activeTalkers.removeValue(forKey: id) != nil
        activeHandsFree.remove(id)
        session.talkActive = false
        session.talkRejected = false
        if !wasActive {
            if activeTalkers.isEmpty { resetCaps() }
            return
        }
        if !activeTalkers.isEmpty {
            log("talk dropped: no audio for 1.5s [\(session.device.label)]")
            return
        }
        if dictationKey.isActive {
            log("talk aborted: no audio for 1.5s [\(session.device.label)]")
            dictationKey.endNow()
        }
        activeHandsFree.removeAll()
        resetCaps()
    }

    /// New ACK session for one device: reset only that session; if it was the sole active
    /// talker release the key, otherwise keep the key held for the remaining talkers.
    func sessionRebooted(_ session: Receiver) {
        let id = ObjectIdentifier(session)
        let wasActive = activeTalkers.removeValue(forKey: id) != nil
        activeHandsFree.remove(id)
        session.talkActive = false
        session.talkRejected = false
        if wasActive && activeTalkers.isEmpty {
            if dictationKey.isActive { dictationKey.endNow() }
            returnQueued = false
            activeHandsFree.removeAll()
            resetCaps()
        }
    }

    func handleEnter(session: Receiver) {
        let label = session.device.label
        if !activeTalkers.isEmpty {
            // Safety net for an ENTER that raced with a recording: PLUS while recording cancels.
            log("enter during recording -> cancel [\(label)]")
            cancelAllActiveSessions()
            dictationKey.cancelNow()
        } else if dictationKey.isActive {
            log("enter queued (dictation active) [\(label)]")
            queueEnterReturn()
        } else {
            dictationKey.tapReturn()
            log("enter [\(label)]")
        }
    }

    func handleCancel(from session: Receiver) {
        cancelAllActiveSessions()
        dictationKey.cancelNow()
        log("cancel (Escape) [\(session.device.label)]")
    }

    private func cancelAllActiveSessions() {
        for session in sessions {
            session.talkActive = false
            session.talkRejected = false
            session.stream.reset()
        }
        activeTalkers.removeAll()
        activeHandsFree.removeAll()
        resetCaps()
        returnQueued = false
    }

    private func resetCaps() {
        holdCapped = false
        handsFreeCapped = false
        holdStarted = .distantPast
        handsFreeStarted = .distantPast
    }

    func noteHeard(_ session: Receiver) {
        let now = Date()
        let gap = now.timeIntervalSince(lastHeard) > 5
        lastHeard = now
        if (!inputSwitchedToFlowMic && !inputAlreadyFlowMic) || gap {
            if gap { log("device connected [\(session.device.label)] (\(session.device.host))") }
            activateFlowMicInput()
        }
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
        guard current != flowMic else {
            // Flow Mic was already selected (user choice or a prior switch): don't claim
            // ownership, so we never restore over it, but don't re-query CoreAudio per packet.
            inputAlreadyFlowMic = true
            return
        }
        previousInputUID = currentUID
        inputSwitchedToFlowMic = true
        inputAlreadyFlowMic = false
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
        inputAlreadyFlowMic = false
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
}

/// One paired device's protocol v4 session: its own connection, ephemeral key, sequences and
/// audio stream. Runs entirely on `hub.queue`.
final class Receiver: @unchecked Sendable {
    unowned let hub: ReceiverHub
    let device: PairedDevice
    let stream = AudioStream()
    private var clientNonce: Data
    private var macEphKey: P256.KeyAgreement.PrivateKey
    private var macEphPub: Data
    private var retiredDeviceNonces: [Data] = []
    private var unknownDeviceLogged = false
    private var lastAudio = Date.distantPast
    private var connection: NWConnection?
    private var connectionStarted = Date.distantPast
    private var lastHeard = Date.distantPast  // any authenticated packet from this device
    private var lastResolveLog = Date.distantPast
    private var lastEnterSeq: UInt32?
    private var subscribeSeq: UInt32 = 0
    private var sessionKey: SymmetricKey?
    private var deviceNonce: Data?
    private var lastAckSeq: UInt32?
    private var lastAudioSeq: UInt32?
    private var lastCancelSeq: UInt32?
    private var rejectedPackets = 0
    private var replayDrops = 0
    var talkPackets = 0
    var talkLost = 0
    var talkStarted = Date()
    var talkPeak: Int16 = 0
    private var lastStatus = ""
    var talkActive = false
    var talkRejected = false

    init(hub: ReceiverHub, device: PairedDevice) {
        self.hub = hub
        self.device = device
        self.clientNonce = Data((0..<clientNonceSize).map { _ in UInt8.random(in: 0...255) })
        let eph = P256.KeyAgreement.PrivateKey()
        self.macEphKey = eph
        self.macEphPub = eph.publicKey.x963Representation
    }

    /// Fresh client nonce and ephemeral key for every connection; paired with retired
    /// device nonces, old ACKs/audio cannot be replayed across a device reboot.
    private func rotateHandshake() {
        clientNonce = Data((0..<clientNonceSize).map { _ in UInt8.random(in: 0...255) })
        let eph = P256.KeyAgreement.PrivateKey()
        macEphKey = eph
        macEphPub = eph.publicKey.x963Representation
    }

    func shutdown() {
        connection?.cancel()
        connection = nil
        hub.mixer.remove(stream)
        stream.reset()
    }

    func tick(now: Date) {
        // Device vanished mid-talk (reboot, out of range): never leave the key held.
        if talkActive && now.timeIntervalSince(lastAudio) > 1.5 {
            hub.sessionAudioTimedOut(self)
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
        // Re-resolve the device host if it went quiet (reboot, new DHCP lease).
        if connection == nil || (now.timeIntervalSince(lastHeard) > 5 && now.timeIntervalSince(connectionStarted) > 5) {
            if connection != nil && now.timeIntervalSince(lastResolveLog) > 60 {
                lastResolveLog = now
                log("device silent for 5s; re-resolving \(device.host) [\(device.label)]")
            }
            connect()
        }
        sendSubscribe()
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
        lastHeard = Date()
        hub.noteHeard(self)
    }

    private func connect() {
        connection?.cancel()
        rotateHandshake()
        let conn = NWConnection(host: .init(device.host), port: .init(rawValue: devicePort)!, using: .udp)
        conn.stateUpdateHandler = { [device] state in
            switch state {
            case .failed(let error), .waiting(let error):
                log("connection [\(device.label)] \(state): \(error)")
            default: break
            }
        }
        conn.start(queue: hub.queue)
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
        transcript.append(hub.macPub)
        let sig: P256.Signing.ECDSASignature
        do {
            sig = try hub.macKey.signature(for: transcript)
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
        packet.append(hub.macPub)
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
            guard !retiredDeviceNonces.contains(dn) else {
                rejectedPackets += 1
                return
            }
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
            transcript.append(hub.macPub)
            guard devKey.isValidSignature(sig, for: transcript) else {
                rejectedPackets += 1
                return
            }
            // Pinning is established over trusted USB (scripts/pair-device.sh writes
            // ~/.config/flowmic/device_pub or devices/<id>/device_pub); never TOFU over Wi-Fi.
            guard constantTimeEqual(devPub, device.pub) else {
                rejectedPackets += 1
                if !unknownDeviceLogged {
                    log("rejected: unknown device \(fingerprint(devPub)) (pinned \(fingerprint(device.pub)))")
                    unknownDeviceLogged = true
                }
                return
            }
            // Duplicate ACK guard for the same device_nonce: strictly newer seq required.
            if dn == deviceNonce, let last = lastAckSeq, !seqNewer(seq, than: last) { return }
            let firstSession = sessionKey == nil || deviceNonce != dn
            if let old = deviceNonce, old != dn {
                retiredDeviceNonces.append(old)
                if retiredDeviceNonces.count > 32 { retiredDeviceNonces.removeFirst() }
            }
            sessionKey = key
            deviceNonce = dn
            lastAckSeq = seq
            if firstSession {
                log("session authenticated [\(device.label)]")
                // New device boot/session: its audio sequence restarts at 0, and an old
                // talk belongs to the previous session.
                lastAudioSeq = nil
                lastEnterSeq = nil
                lastCancelSeq = nil
                hub.sessionRebooted(self)
                stream.reset()
            }
            noteHeard()
            let status = "battery \(battery == 255 ? "?" : "\(battery)%")\(flags & flagCharging != 0 ? " (charging)" : "")"
            if status != lastStatus {
                log("[\(device.label)] \(status)")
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
                    hub.talkRestart(session: self)
                }
                stream.reset()
                talkPackets = 0
                talkLost = 0
                talkStarted = now
                talkPeak = 0
                talkActive = true
                if hub.allowStart(at: now) {
                    talkRejected = false
                    hub.talkAccepted(session: self, at: now)
                } else {
                    talkRejected = true
                    log("talk rate limited (\(hub.startLimit)/min): ignoring start [\(device.label)]")
                }
            }
            let accepted = talkActive && !talkRejected
            if accepted {
                lastAudio = now
                if flags & flagHandsFree != 0 && flags & flagEnd == 0 {
                    hub.noteHandsFree(session: self, at: now)
                }
                talkPackets += 1
                plain.withUnsafeBytes { raw in
                    for i in stride(from: 0, to: raw.count - 1, by: 2) {
                        let s = Int16(littleEndian: raw.loadUnaligned(fromByteOffset: i, as: Int16.self))
                        talkPeak = max(talkPeak, s == .min ? .max : abs(s))
                    }
                    stream.push(raw)
                }
            }
            if flags & flagEnd != 0 {
                if talkActive { hub.talkEnded(session: self, at: now) }
                talkActive = false
                talkRejected = false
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
            hub.handleEnter(session: self)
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
            hub.handleCancel(from: self)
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
let devices = loadPairedDevices()
guard !devices.isEmpty else {
    log("fatal: no paired device; run ./scripts/pair-device.sh over USB (expected \(secretsDir)/devices/<id>/device_pub or \(secretsDir)/device_pub)")
    exit(1)
}
log("computer identity \(macFingerprint); loaded \(devices.count) paired device(s)")
for d in devices {
    log("paired device \(d.label): host \(d.host), fingerprint \(fingerprint(d.pub))")
}
let hub = ReceiverHub(devices: devices, macKey: macKey, macPub: macPub)
let outputUnit = startOutput(device: feed, mixer: hub.mixer)
hub.start()

// Release a held dictation key before exiting on SIGINT/SIGTERM.
var signalSources: [DispatchSourceSignal] = []
for sig in [SIGINT, SIGTERM] {
    signal(sig, SIG_IGN)
    let source = DispatchSource.makeSignalSource(signal: sig, queue: .main)
    source.setEventHandler { hub.stop { exit(0) } }
    source.resume()
    signalSources.append(source)
}
let hosts = devices.map { "\($0.host):\(devicePort)" }.joined(separator: ", ")
log("flowmic receiver running; subscribing to \(hosts) (protocol v4, mutual pinned ECDH + AES-256-GCM); dictation key \(hub.dictationKeyEnabled ? "Fn" : "off")")
dispatchMain()
