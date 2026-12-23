#include "sshd/sshd_platform.h"

#include <QFile>
#include <QStandardPaths>

QString bssh_sshd_platform::data_directory() const {
	return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
}

bool bssh_sshd_platform::server_process_alive(qint64 pid) const {
	if (pid <= 0) return false;
	QFile cmdline(QStringLiteral("/proc/%1/cmdline").arg(pid));
	if (!cmdline.open(QIODevice::ReadOnly)) return false;
	return !cmdline.readAll().split('\0').value(0).isEmpty();   /* a zombie has none */
}
