#pragma once
#include "UiLanguage.h"
#include "SharedRuntime.h"
#include <QtCore>

struct AnalysisEntry {
    QString language, path, label, variant;
    QString key() const { return path + QChar(0x1f) + variant; }
    bool nativeProject() const { return language == "c++" && !variant.isEmpty(); }
};

// 语言来自工程入口及已扫描源码；C++ 始终需要真实编译数据库，不从 .sln 猜编译参数。
inline QString projectLanguage(const QFileInfo &file) {
    const auto suffix = file.suffix().toLower(), name = file.fileName().toLower();
    if (suffix == "csproj") return "c#";
    if (suffix == "vcxproj" || name == "compile_commands.json") return "c++";
    if (suffix == "pyproj" || name == "pyproject.toml") return "python";
    if (suffix == "esproj" || suffix == "njsproj" || name == "tsconfig.json" || name == "jsconfig.json" || (name.endsWith(".json") && (name.startsWith("tsconfig.") || name.startsWith("jsconfig.")))) return "javascript";
    if (name.startsWith("vividcode.java.") && name.endsWith(".json")) return "java";
    return {};
}

inline QSet<QString> projectLanguages(const QFileInfo &file) {
    if (file.suffix().compare("sln", Qt::CaseInsensitive) != 0) {
        const auto language = projectLanguage(file);
        return language.isEmpty() ? QSet<QString>{} : QSet<QString>{language};
    }
    QFile solution(file.absoluteFilePath());
    if (!solution.open(QIODevice::ReadOnly)) return {};
    QTextStream stream(&solution);
    static const QRegularExpression projectLine(R"re(^\s*Project\("[^"]+"\)\s*=\s*"[^"]*"\s*,\s*"([^"]+)")re", QRegularExpression::CaseInsensitiveOption);
    QSet<QString> languages;
    while (!stream.atEnd()) {
        const auto match = projectLine.match(stream.readLine());
        if (!match.hasMatch()) continue;
        const auto language = projectLanguage(QFileInfo(QDir::fromNativeSeparators(match.captured(1))));
        if (!language.isEmpty()) languages.insert(language);
    }
    return languages;
}

inline QStringList nativeVariants(const QFileInfo &entry) {
    QFile file(entry.absoluteFilePath());
    if (!file.open(QIODevice::ReadOnly)) return {};
    QStringList values;
    if (entry.suffix().compare("sln", Qt::CaseInsensitive) == 0) {
        QTextStream stream(&file);
        bool section = false;
        while (!stream.atEnd()) {
            const QString line = stream.readLine().trimmed();
            if (line.startsWith("GlobalSection(SolutionConfigurationPlatforms)")) section = true;
            else if (line == "EndGlobalSection") section = false;
            else if (section && line.contains('=')) values << line.section('=', 0, 0).trimmed();
        }
    } else {
        QXmlStreamReader xml(&file);
        while (!xml.atEnd()) {
            xml.readNext();
            if (xml.isStartElement() && xml.name() == u"ProjectConfiguration")
                values << xml.attributes().value("Include").toString();
        }
    }
    values.removeAll(QString()); values.removeDuplicates();
    const int preferred = values.indexOf("Debug|x64");
    if (preferred > 0) values.move(preferred, 0);
    return values;
}

inline QStringList managedValues(const QFileInfo &project, const QStringList &names) {
    QStringList values;
    QFile file(project.absoluteFilePath());
    if (!file.open(QIODevice::ReadOnly)) return values;
    QXmlStreamReader xml(&file);
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isStartElement() && names.contains(xml.name().toString())) {
            for (const auto &text : xml.readElementText().split(';', Qt::SkipEmptyParts))
                if (!text.contains('$') && !text.trimmed().isEmpty()) values << text.trimmed();
        }
    }
    values.removeDuplicates();
    return values;
}

inline QList<AnalysisEntry> detectAnalysisEntries(const QString &root, const QStringList &sources, const QString &imported = {},
                                                   bool importedDatabase = false, QStringList descriptors = {}) {
    QList<AnalysisEntry> result;
    const QDir base(root);
    QSet<QString> seen, languages;
    const auto add = [&](QString language, const QString &path, QString label, QString variant = {}) {
        AnalysisEntry entry{language, path, label, variant};
        const QString key = language + ':' + entry.key();
        if (!seen.contains(key)) result.append(entry);
        seen.insert(key);
    };
    const auto addFile = [&](const QString &language, const QFileInfo &file) {
        add(language, file.absoluteFilePath(), base.relativeFilePath(file.absoluteFilePath()));
    };
    for (const auto &file : base.entryInfoList(QDir::Files | QDir::Readable | QDir::NoSymLinks))
        if (!projectLanguage(file).isEmpty() || file.suffix().compare("sln", Qt::CaseInsensitive) == 0) descriptors << file.fileName();
    if (QFileInfo::exists(base.filePath("build/compile_commands.json"))) descriptors << "build/compile_commands.json";
    descriptors.removeDuplicates(); descriptors.sort(Qt::CaseInsensitive);
    std::stable_sort(descriptors.begin(), descriptors.end(), [](const QString &a, const QString &b) {
        return a.count('/') < b.count('/');
    });
    if (!imported.isEmpty()) descriptors.prepend(imported);
    QList<QFileInfo> native, managed, profiles;
    for (const QString &path : descriptors) {
        const QFileInfo file(base.absoluteFilePath(path));
        if (!file.isFile() || file.isSymLink() || file.isJunction()) continue;
        const auto members = projectLanguages(file);
        languages.unite(members);
        const auto suffix = file.suffix().toLower();
        if ((importedDatabase && file.absoluteFilePath() == imported) || file.fileName().compare("compile_commands.json", Qt::CaseInsensitive) == 0)
            addFile("c++", file);
        else if (suffix == "sln") {
            if (members.contains("c++")) native.append(file);
            if (members.contains("c#")) addFile("c#", file);
        } else if (suffix == "csproj") managed << file;
        else if (suffix == "vcxproj") native << file;
        else profiles << file;
    }
    // Prefer the solution so its per-member configuration mappings take effect.
    std::stable_sort(native.begin(), native.end(), [](const QFileInfo &a, const QFileInfo &b) {
        return a.suffix().compare("sln", Qt::CaseInsensitive) == 0 && b.suffix().compare("sln", Qt::CaseInsensitive) != 0;
    });
    for (const auto &file : native)
        for (const QString &variant : nativeVariants(file))
            add("c++", file.absoluteFilePath(), base.relativeFilePath(file.absoluteFilePath()) + " · " + variant, variant);
    for (const auto &file : managed) addFile("c#", file);

    const auto state = [&](const QString &suffix) {
        QFile file(VividCode::semanticDirectory(root) + suffix);
        return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
    };
    const auto cpp = state("/config.json");
    const QFileInfo previous(cpp.value("compile_commands").toString());
    if (cpp.value("visual_project").toString().isEmpty() && previous.isFile() && !previous.isSymLink()) addFile("c++", previous);
    const QSet<QString> cppExt{"c","cc","cpp","cxx","h","hh","hpp","hxx","inl","ipp"};
    const QSet<QString> jsExt{"js","jsx","mjs","cjs","ts","tsx","mts","cts"};
    for (const QString &source : sources) {
        const auto ext = QFileInfo(source).suffix().toLower();
        if (cppExt.contains(ext)) languages << "c++";
        else if (ext == "cs") languages << "c#";
        else if (ext == "java") languages << "java";
        else if (jsExt.contains(ext)) languages << "javascript";
        else if (ext == "py" || ext == "pyi" || ext == "pyw") languages << "python";
    }
    for (const QString &lang : {QString("python"), QString("javascript"), QString("java")}) {
        if (!languages.contains(lang) && state('/' + lang + "/config.json").isEmpty()) continue;
        if (lang == "java" && QFileInfo::exists(base.filePath("vividcode.java.json")))
            addFile(lang, QFileInfo(base.filePath("vividcode.java.json")));
        const QString scope = lang == "javascript" ? UiLanguage::text("All configurations and loose sources") : UiLanguage::text("Project source");
        add(lang, base.absolutePath(), scope + " · " + base.dirName());
        for (const auto &file : profiles) {
            if (projectLanguage(file) != lang) continue;
            if (lang == "javascript" && file.suffix().toLower() != "json") continue;
            addFile(lang, file);
        }
    }
    for (const auto &lang : {QString("c++"), QString("c#")})
        if (languages.contains(lang) && std::none_of(result.begin(), result.end(), [&](const AnalysisEntry &e){return e.language == lang;}))
            add(lang, {}, lang == "c++" ? UiLanguage::text("C++ project (compilation database not found)") : UiLanguage::text("C# project (.sln / .csproj not found)"));
    return result;
}
