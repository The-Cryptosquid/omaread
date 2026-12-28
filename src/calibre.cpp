#include "calibre.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QHash>
#include <QImageReader>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QStringList>
#include <QtConcurrent>

#include <algorithm>
#include <atomic>

namespace {

// The formats Omaread reads, the best to read first: an EPUB is set for the
// window, where a PDF's pages are pictures.
const QStringList formats = {"EPUB", "CBZ", "CBR", "CB7", "CBT", "PDF", "MD", "MARKDOWN", "TXT"};

QString databaseOf(const QString &folder) {
    return folder + "/metadata.db";
}

QString stampOf(const QString &folder) {
    const QFileInfo info(databaseOf(folder));
    return QString::number(info.size()) + ':' + QString::number(info.lastModified().toMSecsSinceEpoch());
}

bool readFrom(const QSqlDatabase &database, const QString &folder, QList<Calibre::Item> *items) {
    QSqlQuery query(database);
    query.setForwardOnly(true);

    // Each book's file: the best of its formats, by its place in the list.
    QHash<int, std::pair<qsizetype, QString>> files;
    if (!query.exec("SELECT book, format, name FROM data"))
        return false;
    while (query.next()) {
        const QString format = query.value(1).toString().toUpper();
        const qsizetype rank = formats.indexOf(format);
        const int book = query.value(0).toInt();
        if (rank >= 0 && (!files.contains(book) || rank < files.value(book).first))
            files.insert(book, {rank, query.value(2).toString() + '.' + format.toLower()});
    }

    // Its authors, in the order calibre names them. Calibre keeps a comma in
    // a name as a bar.
    QHash<int, QStringList> authors;
    if (!query.exec("SELECT l.book, a.name FROM books_authors_link l JOIN authors a ON a.id = l.author ORDER BY l.id"))
        return false;
    while (query.next())
        authors[query.value(0).toInt()] << query.value(1).toString().replace('|', ',');

    QHash<int, QString> series;
    if (!query.exec("SELECT l.book, s.name FROM books_series_link l JOIN series s ON s.id = l.series"))
        return false;
    while (query.next())
        series.insert(query.value(0).toInt(), query.value(1).toString());

    if (!query.exec("SELECT id, uuid, title, path, series_index, has_cover, strftime('%s', timestamp) FROM books"))
        return false;
    while (query.next()) {
        const int id = query.value(0).toInt();
        const auto file = files.constFind(id);
        if (file == files.cend())
            continue;
        const QString directory = folder + '/' + query.value(3).toString();
        Calibre::Item item;
        item.uuid = query.value(1).toString();
        item.path = directory + '/' + file->second;
        item.title = query.value(2).toString();
        // What calibre calls a book whose author it wasn't told.
        item.author = authors.value(id) == QStringList{"Unknown"} ? QString() : authors.value(id).join(" & ");
        item.series = series.value(id);
        item.seriesIndex = item.series.isEmpty() ? 0 : query.value(4).toDouble();
        item.added = std::max(0LL, query.value(6).toLongLong()) * 1000;
        const QFileInfo info(item.path);
        item.exists = info.exists();
        item.size = info.size();
        if (query.value(5).toBool()) {
            const QString cover = directory + "/cover.jpg";
            const QSize size = QImageReader(cover).size();
            if (size.isValid() && size.height() > 0) {
                item.cover = cover;
                item.aspect = double(size.width()) / size.height();
            }
        }
        items->append(item);
    }
    // A query cut short by an error ends as one that is done.
    return !query.lastError().isValid();
}

} // namespace

Calibre::Calibre(QObject *parent) : QObject(parent) {
    // Calibre writes its database a few times over for one change.
    m_settle.setSingleShot(true);
    m_settle.setInterval(700);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, &m_settle, qOverload<>(&QTimer::start));
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, &m_settle, qOverload<>(&QTimer::start));
    connect(&m_settle, &QTimer::timeout, this, [this] {
        watch();
        if (stampOf(m_folder) != m_stamp)
            start();
    });
}

QString Calibre::configuredFolder() {
    QString config = qEnvironmentVariable("CALIBRE_CONFIG_DIRECTORY");
    if (config.isEmpty()) {
        config = qEnvironmentVariable("XDG_CONFIG_HOME");
        config = (config.isEmpty() ? QDir::homePath() + "/.config" : config) + "/calibre";
    }
    QFile file(config + "/global.py.json");
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const QString folder = QJsonDocument::fromJson(file.readAll()).object().value("library_path").toString();
    return isLibrary(folder) ? QDir::cleanPath(folder) : QString();
}

bool Calibre::isLibrary(const QString &folder) {
    return !folder.isEmpty() && QFileInfo(databaseOf(folder)).isFile();
}

bool Calibre::read(const QString &folder, QList<Item> *items) {
    // A connection belongs to the thread that made it, so each reading has
    // its own, let go before it is removed.
    static std::atomic_int next = 0;
    const QString name = "calibre-" + QString::number(++next);
    bool done = false;
    {
        QSqlDatabase database = QSqlDatabase::addDatabase("QSQLITE", name);
        database.setDatabaseName(databaseOf(folder));
        // Never written, nor made where there is none; and calibre, saving
        // as it's read, is waited for.
        database.setConnectOptions("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=3000");
        done = database.open() && readFrom(database, folder, items);
    }
    QSqlDatabase::removeDatabase(name);
    return done;
}

void Calibre::setFolder(const QString &folder) {
    const QString clean = folder.isEmpty() ? QString() : QDir::cleanPath(folder);
    if (clean == m_folder)
        return;
    m_folder = clean;
    m_items.clear();
    m_stamp.clear();
    m_asked = m_loading = m_failed = false;
    // A reading of the library before is dropped when it's done.
    ++m_generation;
    if (const QStringList watched = m_watcher.files() + m_watcher.directories(); !watched.isEmpty())
        m_watcher.removePaths(watched);
    emit changed();
}

void Calibre::load() {
    if (m_folder.isEmpty() || (m_asked && !m_failed))
        return;
    m_asked = true;
    watch();
    start();
}

// The folder, as calibre or a sync puts a new database in the old one's
// place; and the database, written where it is.
void Calibre::watch() {
    const QStringList watched = m_watcher.files() + m_watcher.directories();
    for (const QString &path : {m_folder, databaseOf(m_folder)})
        if (!watched.contains(path) && QFileInfo::exists(path))
            m_watcher.addPath(path);
}

void Calibre::start() {
    struct Result {
        QList<Item> items;
        bool done = false;
    };
    const int generation = ++m_generation;
    const QString stamp = stampOf(m_folder);
    m_loading = true;
    emit changed();
    auto *watcher = new QFutureWatcher<Result>(this);
    connect(watcher, &QFutureWatcher<Result>::finished, this, [this, watcher, generation, stamp] {
        watcher->deleteLater();
        if (generation != m_generation)
            return;
        const Result result = watcher->result();
        m_loading = false;
        m_failed = !result.done;
        if (result.done) {
            m_items = result.items;
            m_stamp = stamp;
        }
        emit changed();
        // Changed again as it was read: once more, when it's still.
        if (result.done && stampOf(m_folder) != stamp)
            m_settle.start();
    });
    watcher->setFuture(QtConcurrent::run([folder = m_folder] {
        Result result;
        result.done = read(folder, &result.items);
        return result;
    }));
}
