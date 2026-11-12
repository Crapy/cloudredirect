#pragma once
#include <QString>

// Both artifacts live in an immutable release directory. The public filenames
// resolve through one atomically replaced `current` symlink.
bool installNativePair(const QString &sourceSo, const QString &sourceCli,
                       const QString &dataDirectory, QString &error);
