// SPDX-License-Identifier: GPL-2.0-or-later

#include <QCoreApplication>
#include <QDebug>
#include <QStandardPaths>
#include <QString>
#include <QTemporaryFile>
#ifdef Q_OS_FREEBSD
#include <libusb.h>
#else
#include <libusb-1.0/libusb.h>
#endif
#include <memory>

#include "ezusb.h"
#include "scopedevice.h"
#include "uploadFirmware.h"

#include "dsomodel.h"

#define TR( str ) ( QString( "UploadFirmware: " ) + QCoreApplication::translate( "UploadFirmware", str ) )

bool UploadFirmware::startUpload( ScopeDevice *scopeDevice ) {
    if ( scopeDevice->isConnected() || !scopeDevice->needsFirmware() )
        return false;

    // Open device
    libusb_device_handle *handle;
    int status = libusb_open( scopeDevice->getUSBDevice(), &handle );
    if ( status != LIBUSB_SUCCESS ) {
        handle = nullptr;
        errorMessage = TR( "Couldn't open device: %1" ).arg( libUsbErrorString( status ) );
        return false;
    }

    // Write firmware from resources to temp files
    const QString firmwareName = QString( "%1-firmware.hex" ).arg( scopeDevice->getModel()->firmwareToken );
    QFile firmwareRes( ":/firmware/" + firmwareName );
    std::unique_ptr< QTemporaryFile > temp_firmware_path;
    QString firmwarePath;
    if ( firmwareRes.exists() ) {
        temp_firmware_path.reset( QTemporaryFile::createNativeFile( firmwareRes ) );
        if ( !temp_firmware_path ) {
            libusb_close( handle );
            return false;
        }
        temp_firmware_path->open();
        firmwarePath = temp_firmware_path->fileName();
    } else {
        // Firmware that cannot be distributed with OpenHantek (e.g. the stock DSO-6082BE firmware)
        // is searched in the data directories, e.g. ~/.local/share/OpenHantek/OpenHantek6022/firmware/
        firmwarePath = QStandardPaths::locate( QStandardPaths::AppDataLocation, "firmware/" + firmwareName );
        if ( firmwarePath.isEmpty() )
            firmwarePath = QStandardPaths::locate( QStandardPaths::GenericDataLocation, "openhantek/firmware/" + firmwareName );
        if ( firmwarePath.isEmpty() ) {
            errorMessage = TR( "Firmware %1 not found, please extract it from the Hantek driver into %2" )
                               .arg( firmwareName,
                                     QStandardPaths::writableLocation( QStandardPaths::AppDataLocation ) + "/firmware/" );
            libusb_close( handle );
            return false;
        }
    }

#ifdef Q_OS_LINUX
    // Detach kernel driver, reported to lead to an error on FreeBSD, MacOSX and Windows
    status = libusb_set_auto_detach_kernel_driver( handle, 1 );
    if ( status != LIBUSB_SUCCESS && status != LIBUSB_ERROR_NOT_SUPPORTED ) {
        errorMessage = TR( "libusb_set_auto_detach_kernel_driver() failed: %1" ).arg( libusb_error_name( status ) );
        libusb_close( handle );
        return false;
    }
#endif

    // We need to claim the first interface (num=0)
    status = libusb_claim_interface( handle, 0 );
    if ( status != LIBUSB_SUCCESS ) {
        errorMessage = TR( "libusb_claim_interface() failed: %1" ).arg( libusb_error_name( status ) );
        libusb_close( handle );
        return false;
    }

    // Write firmware into internal RAM using first stage loader built into EZ-USB hardware
    // use local 8bit encoding (utf8 for Linux, iso-8859-x for Windows)
    status = ezusb_load_ram( handle, firmwarePath.toLocal8Bit().constData(), FX_TYPE_FX2LP, 0,
                             scopeDevice->getVerboseLevel() );
    if ( status != LIBUSB_SUCCESS ) {
        errorMessage = TR( "Writing the main firmware failed: %1" ).arg( libusb_error_name( status ) );
        libusb_release_interface( handle, 0 );
        libusb_close( handle );
        return false;
    }

    status = libusb_release_interface( handle, 0 );
    libusb_close( handle );

    return status == LIBUSB_SUCCESS;
}

const QString &UploadFirmware::getErrorMessage() const { return errorMessage; }
