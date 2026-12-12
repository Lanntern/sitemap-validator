import Foundation
import Security

enum AuditKeychain {
    enum Credential {
        case searchConsole, crux, pageSpeed

        private var service: String {
            switch self {
            case .searchConsole: "com.lanntern.site-audit.search-console"
            case .crux: "com.lanntern.site-audit.crux"
            case .pageSpeed: "com.lanntern.site-audit.pagespeed"
            }
        }

        var query: [String: Any] {
            [kSecClass as String: kSecClassGenericPassword,
             kSecAttrService as String: service,
             kSecAttrAccount as String: self == .searchConsole ? "read-only-access-token" : "api-key"]
        }
    }

    struct Failure: LocalizedError {
        let status: OSStatus
        var errorDescription: String? {
            "Keychain: " + (SecCopyErrorMessageString(status, nil) as String? ?? "OS error \(status)")
        }
    }

    static func token(_ credential: Credential = .searchConsole) throws -> String? {
        var request = credential.query
        request[kSecReturnData as String] = true
        request[kSecMatchLimit as String] = kSecMatchLimitOne
        var result: CFTypeRef?
        let status = SecItemCopyMatching(request as CFDictionary, &result)
        if status == errSecItemNotFound { return nil }
        guard status == errSecSuccess else { throw Failure(status: status) }
        guard let data = result as? Data, let value = String(data: data, encoding: .utf8) else {
            throw Failure(status: errSecDecode)
        }
        return value
    }

    static func exists(_ credential: Credential = .searchConsole) throws -> Bool {
        let status = SecItemCopyMatching(credential.query as CFDictionary, nil)
        if status == errSecItemNotFound { return false }
        guard status == errSecSuccess else { throw Failure(status: status) }
        return true
    }

    static func save(_ value: String, for credential: Credential = .searchConsole) throws {
        let query = credential.query
        let data = Data(value.utf8)
        guard !data.isEmpty, data.count <= 8192, data.allSatisfy({ (33...126).contains($0) }) else {
            throw AppError.invalidToken
        }
        if credential != .searchConsole && value.wholeMatch(of: /[A-Za-z0-9_-]+/) == nil {
            throw AppError.invalidToken
        }
        let update = [kSecValueData as String: data]
        var status = SecItemUpdate(query as CFDictionary, update as CFDictionary)
        if status == errSecItemNotFound {
            var item = query
            item[kSecValueData as String] = data
            status = SecItemAdd(item as CFDictionary, nil)
            if status == errSecDuplicateItem {
                status = SecItemUpdate(query as CFDictionary, update as CFDictionary)
            }
        }
        guard status == errSecSuccess else { throw Failure(status: status) }
    }

    static func remove(_ credential: Credential = .searchConsole) throws {
        let status = SecItemDelete(credential.query as CFDictionary)
        guard status == errSecSuccess || status == errSecItemNotFound else { throw Failure(status: status) }
    }
}
