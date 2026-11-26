#include <QApplication>
#include <QDir>
#include <QFile>
#include <algorithm>
#include "mainwindow.h"

#ifdef Q_OS_WIN
// O driver QPSQL do Qt (qsqlpsql.dll) depende da libpq.dll do PostgreSQL.
// Se ela não estiver junto do executável, procura a instalação padrão do
// PostgreSQL e coloca a pasta bin no PATH antes de carregar o driver.
static void adicionarPostgresAoPath()
{
    QStringList candidatos;
    const QStringList raizes = {
        qEnvironmentVariable("ProgramFiles") + "/PostgreSQL",
        qEnvironmentVariable("ProgramW6432") + "/PostgreSQL",
        "C:/Program Files/PostgreSQL"
    };
    for (const QString &raiz : raizes) {
        QDir d(raiz);
        if (!d.exists())
            continue;
        // versões mais novas primeiro
        QStringList versoes = d.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        std::sort(versoes.begin(), versoes.end(), [](const QString &a, const QString &b) {
            return a.toDouble() > b.toDouble();
        });
        for (const QString &v : versoes) {
            const QString bin = QDir::toNativeSeparators(d.absoluteFilePath(v + "/bin"));
            if (QFile::exists(bin + "/libpq.dll") && !candidatos.contains(bin))
                candidatos << bin;
        }
    }
    if (candidatos.isEmpty())
        return;
    QByteArray path = qgetenv("PATH");
    path = candidatos.first().toLocal8Bit() + ";" + path;
    qputenv("PATH", path);
}
#endif

int main(int argc, char *argv[])
{
#ifdef Q_OS_WIN
    adicionarPostgresAoPath();
#endif
    QApplication app(argc, argv);
    QApplication::setOrganizationName("QEstoqueLoja");
    QApplication::setApplicationName("QEstoqueConversorPG");

    MainWindow w;
    w.show();
    return app.exec();
}
