import Foundation
import Accelerate

enum DSPError: Error {
    case invalidFFTSize
}

final class FFTPlan {
    let fftSize: Int
    private let setup: FFTSetup

    init(fftSize: Int) throws {
        guard fftSize > 0 else {
            throw DSPError.invalidFFTSize
        }
        guard let setup = vDSP_create_fftsetup(vDSP_Length(log2(Float(fftSize))), FFTRadix(kFFTRadix2)) else {
            throw DSPError.invalidFFTSize
        }
        self.fftSize = fftSize
        self.setup = setup
    }

    deinit {
        vDSP_destroy_fftsetup(setup)
    }

    func fftReal(_ samples: [Float]) throws -> ComplexSpectrum {
        guard samples.count <= fftSize else {
            throw DSPError.invalidFFTSize
        }
        var real = Array(repeating: Float.zero, count: fftSize)
        var imag = Array(repeating: Float.zero, count: fftSize)
        real.replaceSubrange(0..<samples.count, with: samples)
        try fftInPlace(real: &real, imag: &imag, forward: true)
        return ComplexSpectrum(real: real, imag: imag)
    }

    func ifftReal(_ spectrum: ComplexSpectrum) throws -> [Float] {
        guard spectrum.real.count == fftSize, spectrum.imag.count == fftSize else {
            throw DSPError.invalidFFTSize
        }
        var real = spectrum.real
        var imag = spectrum.imag
        try fftInPlace(real: &real, imag: &imag, forward: false)
        let scale = 1.0 / Float(fftSize)
        return real.map { $0 * scale }
    }

    private func fftInPlace(real: inout [Float], imag: inout [Float], forward: Bool) throws {
        let count = real.count
        guard count == imag.count, count == fftSize else {
            throw DSPError.invalidFFTSize
        }
        try real.withUnsafeMutableBufferPointer { realBuffer in
            try imag.withUnsafeMutableBufferPointer { imagBuffer in
                guard let realBase = realBuffer.baseAddress, let imagBase = imagBuffer.baseAddress else {
                    throw DSPError.invalidFFTSize
                }
                var split = DSPSplitComplex(realp: realBase, imagp: imagBase)
                vDSP_fft_zip(
                    setup,
                    &split,
                    1,
                    vDSP_Length(log2(Float(count))),
                    forward ? FFTDirection(FFT_FORWARD) : FFTDirection(FFT_INVERSE)
                )
            }
        }
    }
}

enum DSP {
    static func makeLogSweep(sampleRate: Double, seconds: Double, startFrequency: Double, endFrequency: Double) -> [Float] {
        let count = max(1, Int(sampleRate * seconds))
        let t = Float(seconds / log(endFrequency / startFrequency))
        let omega = Float(2.0 * Double.pi * startFrequency) * t

        return (0..<count).map { index in
            let time = Float(index) / Float(sampleRate)
            let phase = omega * (exp(time / t) - 1.0)
            return sin(phase)
        }
    }

    static func makeInverseSweep(from sweep: [Float], sampleRate: Double, startFrequency: Double, endFrequency: Double) -> [Float] {
        let seconds = Double(sweep.count) / sampleRate
        let ratio = log(endFrequency / startFrequency)
        return (0..<sweep.count).map { index in
            let time = Double(index) / sampleRate
            let gain = Float(exp(-time * ratio / seconds))
            return sweep[sweep.count - 1 - index] * gain
        }
    }

    static func normalize(_ samples: [Float], peak: Float = 0.98) -> [Float] {
        guard let maxAmp = samples.map({ abs($0) }).max(), maxAmp > 0 else {
            return samples
        }
        let scale = peak / maxAmp
        return samples.map { $0 * scale }
    }

    static func convolve(_ signal: [Float], _ kernel: [Float]) throws -> [Float] {
        let resultCount = signal.count + kernel.count - 1
        let fftSize = nextPowerOfTwo(resultCount)
        guard fftSize > 0 else {
            throw DSPError.invalidFFTSize
        }

        let setup = vDSP_create_fftsetup(vDSP_Length(log2(Float(fftSize))), FFTRadix(kFFTRadix2))
        guard let setup else {
            throw DSPError.invalidFFTSize
        }
        defer { vDSP_destroy_fftsetup(setup) }

        var realA = Array(repeating: Float.zero, count: fftSize)
        var imagA = Array(repeating: Float.zero, count: fftSize)
        var realB = Array(repeating: Float.zero, count: fftSize)
        var imagB = Array(repeating: Float.zero, count: fftSize)

        realA.replaceSubrange(0..<signal.count, with: signal)
        realB.replaceSubrange(0..<kernel.count, with: kernel)

        try fftInPlace(real: &realA, imag: &imagA, setup: setup, forward: true)
        try fftInPlace(real: &realB, imag: &imagB, setup: setup, forward: true)

        var realOut = Array(repeating: Float.zero, count: fftSize)
        var imagOut = Array(repeating: Float.zero, count: fftSize)

        for index in 0..<fftSize {
            let ar = realA[index]
            let ai = imagA[index]
            let br = realB[index]
            let bi = imagB[index]
            realOut[index] = ar * br - ai * bi
            imagOut[index] = ar * bi + ai * br
        }

        try fftInPlace(real: &realOut, imag: &imagOut, setup: setup, forward: false)

        let scale = 1.0 / Float(fftSize)
        return Array(realOut.prefix(resultCount)).map { $0 * scale }
    }

    static func argMaxMagnitude(left: [Float], right: [Float], search: Range<Int>) -> Int {
        let upperBound = min(search.upperBound, min(left.count, right.count))
        let lowerBound = max(0, search.lowerBound)
        guard lowerBound < upperBound else { return 0 }

        var bestIndex = lowerBound
        var bestValue: Float = -.greatestFiniteMagnitude
        for index in lowerBound..<upperBound {
            let value = abs(left[index]) + abs(right[index])
            if value > bestValue {
                bestValue = value
                bestIndex = index
            }
        }
        return bestIndex
    }

    static func fftReal(_ samples: [Float], fftSize: Int) throws -> ComplexSpectrum {
        try FFTPlan(fftSize: fftSize).fftReal(samples)
    }

    static func ifftReal(_ spectrum: ComplexSpectrum) throws -> [Float] {
        let fftSize = spectrum.real.count
        return try FFTPlan(fftSize: fftSize).ifftReal(spectrum)
    }

    static func zeroSpectrum(size: Int) -> ComplexSpectrum {
        ComplexSpectrum(
            real: Array(repeating: 0, count: size),
            imag: Array(repeating: 0, count: size)
        )
    }

    static func accumulateMultiply(
        input: ComplexSpectrum,
        kernel: ComplexSpectrum,
        into output: inout ComplexSpectrum
    ) {
        for index in 0..<output.real.count {
            let ar = input.real[index]
            let ai = input.imag[index]
            let br = kernel.real[index]
            let bi = kernel.imag[index]
            output.real[index] += ar * br - ai * bi
            output.imag[index] += ar * bi + ai * br
        }
    }

    private static func fftInPlace(real: inout [Float], imag: inout [Float], setup: FFTSetup, forward: Bool) throws {
        let count = real.count
        guard count == imag.count, count > 0 else {
            throw DSPError.invalidFFTSize
        }

        try real.withUnsafeMutableBufferPointer { realBuffer in
            try imag.withUnsafeMutableBufferPointer { imagBuffer in
                guard let realBase = realBuffer.baseAddress, let imagBase = imagBuffer.baseAddress else {
                    throw DSPError.invalidFFTSize
                }

                var split = DSPSplitComplex(realp: realBase, imagp: imagBase)
                vDSP_fft_zip(
                    setup,
                    &split,
                    1,
                    vDSP_Length(log2(Float(count))),
                    forward ? FFTDirection(FFT_FORWARD) : FFTDirection(FFT_INVERSE)
                )
            }
        }
    }

    private static func nextPowerOfTwo(_ value: Int) -> Int {
        var power = 1
        while power < value {
            power <<= 1
        }
        return power
    }
}
