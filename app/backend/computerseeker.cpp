#include "computerseeker.h"
#include "computermanager.h"
#include <QTimer>
#include <QFile>
#include <QSslCertificate>

// CoView: the sharer is whoever holds the certificate CoView pinned, at whatever address answered.
// On one PC every CoView's host shares the same addresses, so matching by address is ambiguous.
static const QSslCertificate& coviewServerCert()
{
    static const QSslCertificate cert = [] {
        QFile file(qEnvironmentVariable("COVIEW_SERVER_CERT"));
        return file.open(QIODevice::ReadOnly) ? QSslCertificate(file.readAll()) : QSslCertificate();
    }();
    return cert;
}

ComputerSeeker::ComputerSeeker(ComputerManager *manager, QString computerName, QObject *parent)
    : QObject(parent), m_ComputerManager(manager), m_ComputerName(computerName),
      m_TimeoutTimer(new QTimer(this))
{
    // If we know this computer, send a WOL packet to wake it up in case it is asleep.
    NvComputer* matchingComputer = findMatchingComputer();
    if (matchingComputer) {
        matchingComputer->wake();
    }

    m_TimeoutTimer->setSingleShot(true);
    connect(m_TimeoutTimer, &QTimer::timeout,
            this, &ComputerSeeker::onTimeout);
    connect(m_ComputerManager, &ComputerManager::computerStateChanged,
            this, &ComputerSeeker::onComputerUpdated);
}

void ComputerSeeker::start(int timeout)
{
    m_TimeoutTimer->start(timeout);

    // If we don't know this computer by name, address, or UUID, try adding it
    // manually and see if we can find it by address, hostname, or mDNS.
    //
    // NB: We don't do this unconditionally because it will wipe out the user's
    // manual address if they pass another reachable hostname/address.
    // CoView: always add by address, since a cached entry for the sharer may hold stale addresses
    if (!coviewServerCert().isNull() || !findMatchingComputer()) {
        m_ComputerManager->addNewHostManually(m_ComputerName);
    }

    m_ComputerManager->startPolling();

    // CoView: state-change signals can fire before the sharer matches; check the current state too
    if (!coviewServerCert().isNull()) {
        QTimer* recheck = new QTimer(this);
        connect(recheck, &QTimer::timeout, this, [this] {
            if (NvComputer* computer = findMatchingComputer()) {
                onComputerUpdated(computer);
            }
        });
        recheck->start(500);
    }
}

void ComputerSeeker::onComputerUpdated(NvComputer *computer)
{
    if (!m_TimeoutTimer->isActive()) {
        return;
    }
    // CoView: wait for the app list too, since polling stops once the computer is found
    bool hasApps;
    {
        QReadLocker locker(&computer->lock);
        hasApps = !computer->appList.isEmpty();
    }
    if (matchComputer(computer) && isOnline(computer) && (coviewServerCert().isNull() || hasApps)) {
        m_ComputerManager->stopPollingAsync();
        m_TimeoutTimer->stop();
        emit computerFound(computer);
    }
}

bool ComputerSeeker::matchComputer(NvComputer *computer) const
{
    if (!coviewServerCert().isNull()) {
        QReadLocker locker(&computer->lock);
        return computer->serverCert == coviewServerCert();
    }

    QString value = m_ComputerName.toLower();

    if (computer->name.toLower() == value || computer->uuid.toLower() == value) {
        return true;
    }

    const auto uniqueAddresses = computer->uniqueAddresses();
    for (const NvAddress& addr : uniqueAddresses) {
        if (addr.address().toLower() == value || addr.toString().toLower() == value) {
            return true;
        }
    }

    return false;
}

NvComputer* ComputerSeeker::findMatchingComputer() const
{
    const auto computers = m_ComputerManager->getComputers();
    for (NvComputer* computer : computers) {
        if (this->matchComputer(computer)) {
            return computer;
        }
    }

    return nullptr;
}

bool ComputerSeeker::isOnline(NvComputer *computer) const
{
    return computer->state == NvComputer::CS_ONLINE;
}

void ComputerSeeker::onTimeout()
{
    m_TimeoutTimer->stop();
    m_ComputerManager->stopPollingAsync();
    emit errorTimeout();
}
