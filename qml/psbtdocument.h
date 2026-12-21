// Copyright (c) 2026 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QML_PSBTDOCUMENT_H
#define BITCOIN_QML_PSBTDOCUMENT_H

#include <qml/psbtworktypes.h>

namespace psbtdocument {

// Pure analysis of captured details. No wallet, Node, device or file effect is
// permitted here. Native inspection and the backend service share these rules.
void Qualify(psbtwork::Snapshot& snapshot);

} // namespace psbtdocument

#endif // BITCOIN_QML_PSBTDOCUMENT_H
