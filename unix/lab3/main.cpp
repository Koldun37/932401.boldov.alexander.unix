#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <openssl/evp.h>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

constexpr std::size_t BUFFER_SIZE = 64 * 1024;

struct EvpCtxDeleter {
    void operator()(EVP_MD_CTX* ctx) const noexcept {
        EVP_MD_CTX_free(ctx);
    }
};

using EvpCtxPtr = std::unique_ptr<EVP_MD_CTX, EvpCtxDeleter>;

using DevSizeKey = std::pair<dev_t, off_t>;

struct InodeGroup {
    std::vector<fs::path> paths;
};

struct CanonicalFile {
    fs::path path;
};

enum class CompareResult {
    Equal,
    Different,
    Error
};

enum class LinkResult {
    Replaced,
    AlreadyLinked,
    Failed
};

bool computeSha256(
    const fs::path& filePath,
    std::string& outHash,
    std::string& errorMsg
) {
    std::ifstream file(filePath, std::ios::binary);

    if (!file.is_open()) {
        errorMsg = "Не удалось открыть файл для чтения";
        return false;
    }

    EvpCtxPtr ctx(EVP_MD_CTX_new());

    if (!ctx) {
        errorMsg = "Не удалось выделить контекст OpenSSL EVP";
        return false;
    }

    if (EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) {
        errorMsg = "Ошибка инициализации SHA-256";
        return false;
    }

    std::vector<char> buffer(BUFFER_SIZE);

    while (true) {
        file.read(
            buffer.data(),
            static_cast<std::streamsize>(buffer.size())
        );

        const std::streamsize bytesRead = file.gcount();

        if (bytesRead > 0) {
            if (EVP_DigestUpdate(
                    ctx.get(),
                    buffer.data(),
                    static_cast<std::size_t>(bytesRead)
                ) != 1) {
                errorMsg = "Ошибка обновления SHA-256";
                return false;
            }
        }

        if (file.bad()) {
            errorMsg = "Ошибка ввода-вывода при чтении файла";
            return false;
        }

        if (file.eof()) {
            break;
        }

        if (file.fail()) {
            errorMsg = "Ошибка чтения файла";
            return false;
        }
    }

    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digestLen = 0;

    if (EVP_DigestFinal_ex(
            ctx.get(),
            digest.data(),
            &digestLen
        ) != 1) {
        errorMsg = "Ошибка финализации SHA-256";
        return false;
    }

    std::ostringstream oss;
    oss << std::hex << std::setfill('0');

    for (unsigned int i = 0; i < digestLen; ++i) {
        oss << std::setw(2)
            << static_cast<unsigned int>(digest[i]);
    }

    outHash = oss.str();

    return true;
}

CompareResult filesAreEqual(
    const fs::path& pathA,
    const fs::path& pathB,
    std::string& errorMsg
) {
    std::ifstream fileA(pathA, std::ios::binary);
    std::ifstream fileB(pathB, std::ios::binary);

    if (!fileA.is_open()) {
        errorMsg = "Не удалось открыть первый файл";
        return CompareResult::Error;
    }

    if (!fileB.is_open()) {
        errorMsg = "Не удалось открыть второй файл";
        return CompareResult::Error;
    }

    std::vector<char> bufferA(BUFFER_SIZE);
    std::vector<char> bufferB(BUFFER_SIZE);

    while (true) {
        fileA.read(
            bufferA.data(),
            static_cast<std::streamsize>(bufferA.size())
        );

        fileB.read(
            bufferB.data(),
            static_cast<std::streamsize>(bufferB.size())
        );

        const std::streamsize readA = fileA.gcount();
        const std::streamsize readB = fileB.gcount();

        if (fileA.bad() || fileB.bad()) {
            errorMsg = "Ошибка ввода-вывода при сравнении файлов";
            return CompareResult::Error;
        }

        if (readA != readB) {
            return CompareResult::Different;
        }

        if (readA > 0) {
            if (std::memcmp(
                    bufferA.data(),
                    bufferB.data(),
                    static_cast<std::size_t>(readA)
                ) != 0) {
                return CompareResult::Different;
            }
        }

        const bool eofA = fileA.eof();
        const bool eofB = fileB.eof();

        if (eofA || eofB) {
            return (eofA && eofB)
                ? CompareResult::Equal
                : CompareResult::Different;
        }

        if (fileA.fail() || fileB.fail()) {
            errorMsg = "Неожиданная ошибка чтения при сравнении";
            return CompareResult::Error;
        }
    }
}

LinkResult replaceWithHardLink(
    const fs::path& original,
    const fs::path& duplicate,
    std::string& errorMsg
) {
    struct stat originalStat {};
    struct stat duplicateStat {};

    if (lstat(original.c_str(), &originalStat) != 0) {
        errorMsg = std::string("lstat(original): ") + std::strerror(errno);
        return LinkResult::Failed;
    }

    if (lstat(duplicate.c_str(), &duplicateStat) != 0) {
        errorMsg = std::string("lstat(duplicate): ") + std::strerror(errno);
        return LinkResult::Failed;
    }

    if (!S_ISREG(originalStat.st_mode) || !S_ISREG(duplicateStat.st_mode)) {
        errorMsg = "Один из объектов больше не является обычным файлом";
        return LinkResult::Failed;
    }

    if (originalStat.st_dev != duplicateStat.st_dev) {
        errorMsg = "Файлы находятся на разных файловых системах";
        return LinkResult::Failed;
    }

    if (originalStat.st_ino == duplicateStat.st_ino) {
        return LinkResult::AlreadyLinked;
    }

    fs::path dir = duplicate.parent_path();
    if (dir.empty()) {
        dir = ".";
    }

    const pid_t pid = getpid();
    fs::path tempPath;
    bool linked = false;

    for (unsigned long attempt = 0; attempt < 10000; ++attempt) {
        const std::string tempName =
            ".dedup_tmp_" + std::to_string(pid) + "_" + std::to_string(attempt);

        tempPath = dir / tempName;

        if (link(original.c_str(), tempPath.c_str()) == 0) {
            linked = true;
            break;
        }

        if (errno != EEXIST) {
            errorMsg = std::string("link(): ") + std::strerror(errno);
            return LinkResult::Failed;
        }
    }

    if (!linked) {
        errorMsg = "Не удалось подобрать свободное временное имя";
        return LinkResult::Failed;
    }

    struct stat tempStat {};
    const bool lstatFailed = (lstat(tempPath.c_str(), &tempStat) != 0);
    const int savedTempErrno = lstatFailed ? errno : 0;

    if (lstatFailed ||
        tempStat.st_dev != originalStat.st_dev ||
        tempStat.st_ino != originalStat.st_ino) {

        unlink(tempPath.c_str());
        errorMsg = "Не удалось подтвердить inode временной ссылки";

        if (lstatFailed) {
            errorMsg += ": ";
            errorMsg += std::strerror(savedTempErrno);
        }

        return LinkResult::Failed;
    }

    struct stat currentDuplicateStat {};

    if (lstat(duplicate.c_str(), &currentDuplicateStat) != 0) {
        const int savedErrno = errno;
        unlink(tempPath.c_str());

        errorMsg = std::string("Повторный lstat(duplicate): ") +
                   std::strerror(savedErrno);

        return LinkResult::Failed;
    }

    if (currentDuplicateStat.st_dev != duplicateStat.st_dev ||
        currentDuplicateStat.st_ino != duplicateStat.st_ino) {

        unlink(tempPath.c_str());
        errorMsg = "Файл-дубликат изменился во время обработки";
        return LinkResult::Failed;
    }

    if (std::rename(tempPath.c_str(), duplicate.c_str()) != 0) {
        const int savedErrno = errno;
        unlink(tempPath.c_str());

        errorMsg = std::string("rename(): ") + std::strerror(savedErrno);
        return LinkResult::Failed;
    }

    return LinkResult::Replaced;
}

int main(int argc, char* argv[]) {
    if (argc < 2 || argc > 3) {
        std::cerr
            << "Использование: " << argv[0]
            << " <путь_к_каталогу> [--apply | --dry-run]\n";
        return 1;
    }

    bool applyChanges = true;

    if (argc == 3) {
        const std::string mode = argv[2];

        if (mode == "--apply") {
            applyChanges = true;
        } else if (mode == "--dry-run") {
            applyChanges = false;
        } else {
            std::cerr << "Неизвестный аргумент: " << mode << '\n';
            return 1;
        }
    }

    const fs::path rootDir(argv[1]);
    std::error_code ec;

    const bool rootExists = fs::exists(rootDir, ec);
    if (ec || !rootExists) {
        std::cerr
            << "Ошибка: каталог не существует или недоступен: "
            << rootDir << '\n';
        return 1;
    }

    const bool rootIsDirectory = fs::is_directory(rootDir, ec);
    if (ec || !rootIsDirectory) {
        std::cerr
            << "Ошибка: указанный путь не является каталогом: "
            << rootDir << '\n';
        return 1;
    }

    std::map<DevSizeKey, std::map<ino_t, std::vector<fs::path>>> groups;
    std::size_t scannedFiles = 0;
    std::size_t errors = 0;

    fs::recursive_directory_iterator it(
        rootDir,
        fs::directory_options::skip_permission_denied,
        ec
    );
    const fs::recursive_directory_iterator end;

    if (ec) {
        std::cerr << "Ошибка открытия каталога: " << ec.message() << '\n';
        return 1;
    }

    while (it != end) {
        const fs::path currentPath = it->path();
        struct stat st {};

        if (lstat(currentPath.c_str(), &st) != 0) {
            std::cerr
                << "Предупреждение: не удалось прочитать метаданные '"
                << currentPath.string() << "': "
                << std::strerror(errno) << '\n';
            ++errors;
        } else if (S_ISREG(st.st_mode)) {
            groups[DevSizeKey{st.st_dev, st.st_size}][st.st_ino].push_back(currentPath);
            ++scannedFiles;
        }

        it.increment(ec);
        if (ec) {
            std::cerr
                << "Предупреждение при обходе каталога: "
                << ec.message() << '\n';
            ++errors;
            ec.clear();
        }
    }

    std::size_t replacedPaths = 0;
    std::size_t alreadyLinkedPaths = 0;
    std::size_t plannedPaths = 0;
    std::uintmax_t logicalDeduplicatedBytes = 0;

    for (auto& [devSize, inodeMap] : groups) {
        if (inodeMap.size() < 2) {
            continue;
        }

        std::vector<InodeGroup> inodeGroups;
        inodeGroups.reserve(inodeMap.size());

        for (auto& entry : inodeMap) {
            auto& paths = entry.second;
            std::sort(paths.begin(), paths.end());

            if (!paths.empty()) {
                inodeGroups.push_back(InodeGroup{std::move(paths)});
            }
        }

        std::sort(
            inodeGroups.begin(),
            inodeGroups.end(),
            [](const InodeGroup& a, const InodeGroup& b) {
                return a.paths.front() < b.paths.front();
            }
        );

        std::map<std::string, std::vector<CanonicalFile>> hashIndex;

        for (const auto& group : inodeGroups) {
            if (group.paths.empty()) {
                continue;
            }

            const fs::path& representative = group.paths.front();
            std::string hash;
            std::string errorMsg;

            if (!computeSha256(representative, hash, errorMsg)) {
                std::cerr
                    << "Ошибка вычисления SHA-256 для '"
                    << representative.string() << "': "
                    << errorMsg << '\n';
                ++errors;
                continue;
            }

            auto& candidates = hashIndex[hash];
            const CanonicalFile* matchedFile = nullptr;
            bool compareFailed = false;

            for (const auto& candidate : candidates) {
                std::string compareError;
                const CompareResult result = filesAreEqual(
                    candidate.path,
                    representative,
                    compareError
                );

                if (result == CompareResult::Equal) {
                    matchedFile = &candidate;
                    break;
                }

                if (result == CompareResult::Error) {
                    std::cerr
                        << "Ошибка сравнения '"
                        << candidate.path.string()
                        << "' и '"
                        << representative.string()
                        << "': "
                        << compareError << '\n';
                    ++errors;
                    compareFailed = true;
                    break;
                }
            }

            if (compareFailed) {
                continue;
            }

            if (matchedFile == nullptr) {
                candidates.push_back(CanonicalFile{representative});
                continue;
            }

            const fs::path& masterPath = matchedFile->path;

            if (!applyChanges) {
                for (const auto& dupPath : group.paths) {
                    std::cout
                        << "[DRY-RUN] "
                        << dupPath.string()
                        << " -> "
                        << masterPath.string()
                        << " (SHA-256: "
                        << hash.substr(0, 12)
                        << "...)\n";
                    ++plannedPaths;
                }

                if (devSize.second > 0) {
                    logicalDeduplicatedBytes +=
                        static_cast<std::uintmax_t>(devSize.second);
                }
                continue;
            }

            bool allHandled = true;
            bool anyReplaced = false;

            for (const auto& dupPath : group.paths) {
                std::string linkError;
                const LinkResult result = replaceWithHardLink(
                    masterPath,
                    dupPath,
                    linkError
                );

                switch (result) {
                    case LinkResult::Replaced:
                        std::cout
                            << "[LINK] "
                            << dupPath.string()
                            << " -> "
                            << masterPath.string()
                            << " (SHA-256: "
                            << hash.substr(0, 12)
                            << "...)\n";
                        ++replacedPaths;
                        anyReplaced = true;
                        break;

                    case LinkResult::AlreadyLinked:
                        std::cout
                            << "[SKIP] "
                            << dupPath.string()
                            << " уже использует inode эталонного файла\n";
                        ++alreadyLinkedPaths;
                        break;

                    case LinkResult::Failed:
                        std::cerr
                            << "[ERROR] "
                            << dupPath.string()
                            << ": "
                            << linkError << '\n';
                        ++errors;
                        allHandled = false;
                        break;
                }
            }

            if (allHandled && anyReplaced && devSize.second > 0) {
                logicalDeduplicatedBytes +=
                    static_cast<std::uintmax_t>(devSize.second);
            }
        }
    }

    std::cout << "\n========================================\n";
    std::cout << "                 ГОТОВО\n";
    std::cout << "========================================\n";
    std::cout
        << "Режим: "
        << (applyChanges
            ? "реальная замена файлов"
            : "предварительный просмотр (--dry-run)")
        << '\n';
    std::cout << "Просканировано обычных файлов: " << scannedFiles << '\n';

    if (applyChanges) {
        std::cout << "Фактически заменено путей: " << replacedPaths << '\n';
        std::cout << "Уже использовали эталонный inode: " << alreadyLinkedPaths << '\n';
    } else {
        std::cout << "Путей, запланированных к замене: " << plannedPaths << '\n';
    }

    std::cout
        << "Логический объём устранённых дубликатов: "
        << logicalDeduplicatedBytes << " байт\n";
    std::cout << "Количество ошибок: " << errors << '\n';
    std::cout << "========================================\n";

    if (!applyChanges) {
        std::cout
            << "Для реальной замены запустите программу без --dry-run "
            << "или с аргументом --apply.\n";
    }

    return errors == 0 ? 0 : 2;
}