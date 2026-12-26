// espmic receiver: subscribes to the Waveshare device over UDP and plays its
// push-to-talk audio into the hidden "Waveshare Mic Feed" output, which the
// EspMic driver loops back as the "Waveshare Mic" input device.
//
// Apple frameworks only. Packet format must match firmware/main/main.c.

import AudioToolbox
import CoreAudio
import CoreGraphics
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
    private var isDown = false
    private(set) var handsFree = false
    private var generation = 0

    var isActive: Bool { isDown || handsFree }

    init(queue: DispatchQueue) {
        self.queue = queue
        guard enabled else { return }
        if !CGPreflightPostEventAccess() {
            log("dictation key: Accessibility permission missing; requesting (System Settings > Privacy & Security > Accessibility)")
            _ = CGRequestPostEventAccess()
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
    private var lastAudio = Date.distantPast
    private var connection: NWConnection?
    private var connectionStarted = Date.distantPast
    private var lastHeard = Date.distantPast  // any valid packet from the device
    private var subscribeSeq: UInt32 = 0
    private var lastAudioSeq: UInt32?
    private var talkPackets = 0
    private var talkLost = 0
    private var talkStarted = Date()
    private var talkPeak: Int16 = 0
    private var lastStatus = ""
    private var timer: DispatchSourceTimer?

    init(jitter: JitterBuffer) {
        self.jitter = jitter
        self.dictationKey = DictationKey(queue: queue)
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
        // Device vanished mid-talk (reboot, out of range): never leave the key held.
        if dictationKey.isActive && now.timeIntervalSince(lastAudio) > 1.5 {
            log("talk aborted: no audio for 1.5s")
            dictationKey.endNow()
            lastAudioSeq = nil
        }
        // Re-resolve espmic.local if the device went quiet (reboot, new DHCP lease).
        if connection == nil || (now.timeIntervalSince(lastHeard) > 5 && now.timeIntervalSince(connectionStarted) > 5) {
            if connection != nil { log("device silent for 5s; re-resolving \(deviceHost)") }
            connect()
        }
        sendSubscribe()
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
        var packet = Data("EMIC".utf8)
        packet.append(contentsOf: [1, PacketType.subscribe.rawValue, 0, 0])
        withUnsafeBytes(of: subscribeSeq.littleEndian) { packet.append(contentsOf: $0) }
        subscribeSeq &+= 1
        connection.send(content: packet, completion: .contentProcessed { error in
            if let error { log("send failed: \(error)") }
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
        guard data.count >= headerSize, data.prefix(4) == Data("EMIC".utf8), data[data.startIndex + 4] == 1,
              let type = PacketType(rawValue: data[data.startIndex + 5]) else { return }
        let flags = data[data.startIndex + 6]
        let battery = data[data.startIndex + 7]
        let seq = data.withUnsafeBytes { UInt32(littleEndian: $0.loadUnaligned(fromByteOffset: 8, as: UInt32.self)) }
        if lastHeard.timeIntervalSinceNow < -5 { log("device connected") }
        lastHeard = Date()

        switch type {
        case .ack:
            let status = "battery \(battery == 255 ? "?" : "\(battery)%")\(flags & flagCharging != 0 ? " (charging)" : "")"
            if status != lastStatus {
                log(status)
                lastStatus = status
            }
        case .audio:
            if flags & flagStart != 0 {
                jitter.reset()
                lastAudioSeq = nil
                talkPackets = 0
                talkLost = 0
                talkStarted = Date()
                talkPeak = 0
                dictationKey.press()
                log("talk start")
            }
            lastAudio = Date()
            if flags & flagHandsFree != 0 && !dictationKey.handsFree && flags & flagEnd == 0 {
                dictationKey.enterHandsFree()
                log("hands-free on")
            }
            if let last = lastAudioSeq {
                guard seq &- last < 0x8000_0000, seq != last else { return }  // late or duplicate
                talkLost += Int(seq &- last) - 1
            }
            lastAudioSeq = seq
            talkPackets += 1
            data.withUnsafeBytes { raw in
                let pcm = UnsafeRawBufferPointer(rebasing: raw[headerSize...])
                for i in stride(from: 0, to: pcm.count - 1, by: 2) {
                    let s = Int16(littleEndian: pcm.loadUnaligned(fromByteOffset: i, as: Int16.self))
                    talkPeak = max(talkPeak, s == .min ? .max : abs(s))
                }
                jitter.push(pcm)
            }
            if flags & flagEnd != 0 {
                dictationKey.end(after: jitter.drain() + 0.3)
                let secs = Date().timeIntervalSince(talkStarted)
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
let jitter = JitterBuffer()
let outputUnit = startOutput(device: feed, jitter: jitter)
let receiver = Receiver(jitter: jitter)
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
log("espmic receiver running; subscribing to \(deviceHost):\(devicePort); dictation key \(receiver.dictationKeyEnabled ? "Fn" : "off")")
dispatchMain()
