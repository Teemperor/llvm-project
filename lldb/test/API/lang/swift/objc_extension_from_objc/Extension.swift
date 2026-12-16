import Foundation

extension Device {
  @objc public var nativeArchitectureNonnull: String {
    return nativeArchitecture ?? "unknown"
  }
}
