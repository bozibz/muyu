// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ported from UniXNU local-tools/ocr-frames.swift (commit 733ec93) with --json support.
//
// Recognise the text of screenshots or video frames with macOS Vision.
//   swift ocr-frames.swift FRAME.png [FRAME.png ...]            each recognised line once, in frame order
//   swift ocr-frames.swift --boxes FRAME.png [FRAME.png ...]    every piece of text with its place in the frame
//   swift ocr-frames.swift --json FRAME.png [FRAME.png ...]     JSON object with image dimensions and text lines
//   swift ocr-frames.swift --fast FRAME.png [FRAME.png ...]     use Vision's fast recognition mode
import Foundation
import Vision
import AppKit

var arguments = Array(CommandLine.arguments.dropFirst())
let boxes = arguments.contains("--boxes")
let jsonMode = arguments.contains("--json")
let fast = arguments.contains("--fast")
arguments.removeAll { $0 == "--boxes" || $0 == "--json" || $0 == "--fast" }

struct FrameResult: Codable {
    let path: String
    let name: String
    let width: Int
    let height: Int
    let ok: Bool
    let error: String?
    let lines: [String]
    let items: [TextItem]
}

struct TextItem: Codable {
    let text: String
    let top: Double
    let left: Double
    let height: Double
    let width: Double
}

var seen = Set<String>()
var failed = false
var jsonResults: [FrameResult] = []

for path in arguments {
    let name = (path as NSString).lastPathComponent
    guard let image = NSImage(contentsOfFile: URL(fileURLWithPath: path).path),
          let cg = image.cgImage(forProposedRect: nil, context: nil, hints: nil) else {
        if jsonMode {
            jsonResults.append(FrameResult(path: path, name: name, width: 0, height: 0,
                                           ok: false, error: "cannot read image", lines: [], items: []))
        } else {
            fputs("\(path): cannot read image\n", stderr)
        }
        failed = true
        continue
    }
    let request = VNRecognizeTextRequest()
    request.recognitionLevel = fast ? .fast : .accurate
    request.usesLanguageCorrection = false
    do {
        try VNImageRequestHandler(cgImage: cg, options: [:]).perform([request])
    } catch {
        if jsonMode {
            jsonResults.append(FrameResult(path: path, name: name, width: cg.width, height: cg.height,
                                           ok: false, error: "\(error)", lines: [], items: []))
        } else {
            fputs("\(path): \(error)\n", stderr)
        }
        failed = true
        continue
    }
    let results = (request.results ?? []).sorted { $0.boundingBox.minY > $1.boundingBox.minY }
    var lines: [String] = []
    var items: [TextItem] = []
    for result in results {
        guard let line = result.topCandidates(1).first?.string else { continue }
        let box = result.boundingBox
        if jsonMode {
            lines.append(line)
            items.append(TextItem(text: line, top: Double(1 - box.maxY), left: Double(box.minX),
                                  height: Double(box.height), width: Double(box.width)))
        } else if boxes {
            print(String(format: "%@\t%.5f\t%.5f\t%.5f\t%@", name, 1 - box.maxY, box.minX, box.height, line))
        } else if !seen.contains(line) {
            seen.insert(line)
            print("\(name): \(line)")
        }
    }
    if jsonMode {
        jsonResults.append(FrameResult(path: path, name: name, width: cg.width, height: cg.height,
                                       ok: true, error: nil, lines: lines, items: items))
    }
}

if jsonMode {
    let encoder = JSONEncoder()
    encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
    if let data = try? encoder.encode(jsonResults),
       let text = String(data: data, encoding: .utf8) {
        print(text)
    } else {
        fputs("failed to encode JSON\n", stderr)
        exit(EXIT_FAILURE)
    }
}

if failed { exit(EXIT_FAILURE) }
