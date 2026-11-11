/* ****************************************************************************

 * eID Middleware Project.
 * Copyright (C) 2008-2009 FedICT.
 * Copyright (C) 2019 Caixa Magica Software.
 * Copyright (C) 2011 Vasco Silva - <vasco.silva@caixamagica.pt>
 * Copyright (C) 2012, 2016-2017 André Guerreiro - <aguerreiro1985@gmail.com>
 * Copyright (C) 2017 Luiz Lemos - <luiz.lemos@caixamagica.pt>
 * Copyright (C) 2021 Miguel Figueira - <miguelblcfigueira@gmail.com>
 *
 * This is free software; you can redistribute it and/or modify it
 * under the terms of the GNU Lesser General Public License version
 * 3.0 as published by the Free Software Foundation.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this software; if not, see
 * http://www.gnu.org/licenses/.

**************************************************************************** */
/********************************************************************************
********************************************************************************/
#include <unistd.h>
#include <stdlib.h>
#include <signal.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include "errno.h"

#include "../dialogs.h"
#include "../langUtil.h"

#include <map>
#include <mutex>

#include "Log.h"
#include "Util.h"
#include "MWException.h"
#include "eidErrors.h"
#include "Config.h"
#include "Thread.h"
#include "prefix.h"

using namespace eIDMW;

static std::mutex dlgPinPadInfoCollectorMutex;
std::map<unsigned long, DlgRunningProc *> dlgPinPadInfoCollector;
unsigned long dlgPinPadInfoCollectorIndex = 0;

static std::mutex dlgCMDMsgCollectorMutex;
std::map<unsigned long, DlgRunningProc *> dlgCMDMsgCollector;
unsigned long dlgCMDMsgCollectorIndex = 0;

pid_t current_dlg_pid = 0;

std::string csServerName = "pteiddialogsQTsrv";

bool bRandInitialized = false;

static bool g_bSystemCallsFail = false;

static void writeDialogArguments(writeArgument writeFunc, int fd, void *args) {
#ifdef __APPLE__
	if (fcntl(fd, F_SETNOSIGPIPE, 1) == -1) {
		MWLOG(LEV_WARN, MOD_DLG, "  eIDMW::writeDialogArguments Failed to set F_SETNOSIGPIPE on fd %d: %s", fd,
			  strerror(errno));
	}
	ssize_t written = writeFunc(fd, args);
#else
	sigset_t sigpipeMask, oldMask, pending;
	sigemptyset(&sigpipeMask);
	sigaddset(&sigpipeMask, SIGPIPE);

	sigemptyset(&pending);
	sigpending(&pending);
	const bool sigpipeWasPending = sigismember(&pending, SIGPIPE) == 1;

	pthread_sigmask(SIG_BLOCK, &sigpipeMask, &oldMask);
	ssize_t written = writeFunc(fd, args);

	if (!sigpipeWasPending) {
		sigemptyset(&pending);
		sigpending(&pending);
		if (sigismember(&pending, SIGPIPE) == 1) {
			const struct timespec noWait = {0, 0};
			while (sigtimedwait(&sigpipeMask, NULL, &noWait) == -1 && errno == EINTR) {
			}
		}
	}
	pthread_sigmask(SIG_SETMASK, &oldMask, NULL);
#endif

	if (written < 0) {
		const int writeErrno = (int)-written;
		const char *reason;
		switch (writeErrno) {
		case EPIPE:
			reason = "dialog process closed the pipe before receiving its arguments";
			break;
		case EINTR:
			reason = "write interrupted by a signal before any data was written";
			break;
		case EBADF:
			reason = "invalid or already closed file descriptor";
			break;
		case EAGAIN:
			reason = "pipe is full and the file descriptor is non-blocking";
			break;
		default:
			reason = "unexpected error";
			break;
		}
		MWLOG(LEV_ERROR, MOD_DLG,
			  "  eIDMW::writeDialogArguments Failed to write dialog arguments on fd %d: %s - %s (errno %d)", fd,
			  reason, strerror(writeErrno), writeErrno);
	}
}

/************************
 *       DIALOGS
 ************************/

// TODO: Add Keypad possibility in DlgAskPin(s)
ssize_t eIDMW::writeAskPinArguments(int fd, void *arg) {
	char *buffer;
	char *initBuffer;
	DlgAskPINArguments *pinArg = (DlgAskPINArguments *)(arg);
	int len = sizeof(DlgAskPINArguments);

	buffer = (char *)malloc(len);
	initBuffer = buffer;
	memcpy(buffer, &pinArg->operation, sizeof(pinArg->operation));
	buffer += sizeof(pinArg->operation);
	memcpy(buffer, &pinArg->usage, sizeof(pinArg->usage));
	buffer += sizeof(pinArg->usage);
	memcpy(buffer, &pinArg->pinName, sizeof(pinArg->pinName));
	buffer += sizeof(pinArg->pinName);
	memcpy(buffer, &pinArg->pinInfo, sizeof(pinArg->pinInfo));
	buffer += sizeof(pinArg->pinInfo);
	memcpy(buffer, &pinArg->pin, sizeof(pinArg->pin));
	buffer += sizeof(pinArg->pin);
	memcpy(buffer, &pinArg->returnValue, sizeof(pinArg->returnValue));
	ssize_t written = write(fd, initBuffer, len);
	if (written == -1)
		written = -errno;
	free(initBuffer);
	return written;
}

void eIDMW::readAskPinArguments(int fd, void *arg) {
	char *buffer;
	char *initBuffer;
	DlgAskPINArguments *pinArg = (DlgAskPINArguments *)(arg);
	int len = sizeof(DlgAskPINArguments);
	buffer = (char *)malloc(len);
	read(fd, buffer, len);
	initBuffer = buffer;

	memcpy(&pinArg->operation, buffer, sizeof(pinArg->operation));
	buffer += sizeof(pinArg->operation);
	memcpy(&pinArg->usage, buffer, sizeof(pinArg->usage));
	buffer += sizeof(pinArg->usage);
	memcpy(&pinArg->pinName, buffer, sizeof(pinArg->pinName));
	buffer += sizeof(pinArg->pinName);
	memcpy(&pinArg->pinInfo, buffer, sizeof(pinArg->pinInfo));
	buffer += sizeof(pinArg->pinInfo);
	memcpy(&pinArg->pin, buffer, sizeof(pinArg->pin));
	buffer += sizeof(pinArg->pin);
	memcpy(&pinArg->returnValue, buffer, sizeof(pinArg->returnValue));
	free(initBuffer);
}

ssize_t eIDMW::writeAskPinsArguments(int fd, void *arg)
{
	char *buffer;
	char *initBuffer;
	DlgAskPINsArguments *pinArg = (DlgAskPINsArguments *)(arg);
	int len = sizeof(DlgAskPINsArguments);
	buffer = (char *)malloc(len);
	initBuffer = buffer;
	memcpy(buffer, &pinArg->operation, sizeof(pinArg->operation));
	buffer += sizeof(pinArg->operation);
	memcpy(buffer, &pinArg->usage, sizeof(pinArg->usage));
	buffer += sizeof(pinArg->usage);
	memcpy(buffer, &pinArg->pinName, sizeof(pinArg->pinName));
	buffer += sizeof(pinArg->pinName);
	memcpy(buffer, &pinArg->pin1Info, sizeof(pinArg->pin1Info));
	buffer += sizeof(pinArg->pin1Info);
	memcpy(buffer, &pinArg->pin1, sizeof(pinArg->pin1));
	buffer += sizeof(pinArg->pin1);
	memcpy(buffer, &pinArg->pin2Info, sizeof(pinArg->pin2Info));
	buffer += sizeof(pinArg->pin2Info);
	memcpy(buffer, &pinArg->pin2, sizeof(pinArg->pin2));
	buffer += sizeof(pinArg->pin2);
	memcpy(buffer, &pinArg->returnValue, sizeof(pinArg->returnValue));

	ssize_t written = write(fd, initBuffer, len);
	if (written == -1)
		written = -errno;
	free(initBuffer);
	return written;
}

void eIDMW::readAskPinsArguments(int fd, void *arg) {
	char *buffer;
	char *initBuffer;
	DlgAskPINsArguments *pinArg = (DlgAskPINsArguments *)(arg);
	int len = sizeof(DlgAskPINsArguments);
	buffer = (char *)malloc(len);
	read(fd, buffer, len);
	initBuffer = buffer;

	memcpy(&pinArg->operation, buffer, sizeof(pinArg->operation));
	buffer += sizeof(pinArg->operation);
	memcpy(&pinArg->usage, buffer, sizeof(pinArg->usage));
	buffer += sizeof(pinArg->usage);
	memcpy(&pinArg->pinName, buffer, sizeof(pinArg->pinName));
	buffer += sizeof(pinArg->pinName);
	memcpy(&pinArg->pin1Info, buffer, sizeof(pinArg->pin1Info));
	buffer += sizeof(pinArg->pin1Info);
	memcpy(&pinArg->pin1, buffer, sizeof(pinArg->pin1));
	buffer += sizeof(pinArg->pin1);
	memcpy(&pinArg->pin2Info, buffer, sizeof(pinArg->pin2Info));
	buffer += sizeof(pinArg->pin2Info);
	memcpy(&pinArg->pin2, buffer, sizeof(pinArg->pin2));
	buffer += sizeof(pinArg->pin2);
	memcpy(&pinArg->returnValue, buffer, sizeof(pinArg->returnValue));

	free(initBuffer);
}

void eIDMW::readBadPinArguments(int fd, void *arg)
{
	char *buffer;
	char *initBuffer;
	DlgBadPinArguments *pinArg = (DlgBadPinArguments *)(arg);
	int len = sizeof(DlgBadPinArguments);

	buffer = (char *)malloc(len);
	read(fd, buffer, len);
	initBuffer = buffer;

	memcpy(&pinArg->usage, buffer, sizeof(pinArg->usage));
	buffer += sizeof(pinArg->usage);
	memcpy(&pinArg->pinName, buffer, sizeof(pinArg->pinName));
	buffer += sizeof(pinArg->pinName);
	memcpy(&pinArg->ulRemainingTries, buffer, sizeof(pinArg->ulRemainingTries));
	buffer += sizeof(pinArg->ulRemainingTries);
	memcpy(&pinArg->returnValue, buffer, sizeof(pinArg->returnValue));

	free(initBuffer);
}
ssize_t eIDMW::writeBadPinArguments(int fd, void *arg)
{
	char *buffer;
	char *initBuffer;
	DlgBadPinArguments *pinArg = (DlgBadPinArguments *)(arg);
	int len = sizeof(DlgBadPinArguments);

	buffer = (char *)malloc(len);
	initBuffer = buffer;

	memcpy(buffer, &pinArg->usage, sizeof(pinArg->usage));
	buffer += sizeof(pinArg->usage);
	memcpy(buffer, &pinArg->pinName, sizeof(pinArg->pinName));
	buffer += sizeof(pinArg->pinName);
	memcpy(buffer, &pinArg->ulRemainingTries, sizeof(pinArg->ulRemainingTries));
	buffer += sizeof(pinArg->ulRemainingTries);
	memcpy(buffer, &pinArg->returnValue, sizeof(pinArg->returnValue));

	ssize_t written = write(fd, initBuffer, len);
	if (written == -1)
		written = -errno;
	free(initBuffer);
	return written;
}

ssize_t eIDMW::writeDisplayPinpadInfoArguments(int fd, void *arg)
{
	char *buffer;
	char *initBuffer;
	DlgDisplayPinpadInfoArguments *pinPadInfo = (DlgDisplayPinpadInfoArguments *)(arg);
	int len = sizeof(DlgDisplayPinpadInfoArguments);
	buffer = (char *)malloc(len);
	initBuffer = buffer;
	memcpy(buffer, &pinPadInfo->operation, sizeof(pinPadInfo->operation));
	buffer += sizeof(pinPadInfo->operation);
	memcpy(buffer, &pinPadInfo->reader, sizeof(pinPadInfo->reader));
	buffer += sizeof(pinPadInfo->reader);
	memcpy(buffer, &pinPadInfo->usage, sizeof(pinPadInfo->usage));
	buffer += sizeof(pinPadInfo->usage);
	memcpy(buffer, &pinPadInfo->pinName, sizeof(pinPadInfo->pinName));
	buffer += sizeof(pinPadInfo->pinName);
	memcpy(buffer, &pinPadInfo->message, sizeof(pinPadInfo->message));
	buffer += sizeof(pinPadInfo->message);
	memcpy(buffer, &pinPadInfo->infoCollectorIndex, sizeof(pinPadInfo->infoCollectorIndex));
	buffer += sizeof(pinPadInfo->infoCollectorIndex);
	memcpy(buffer, &pinPadInfo->tRunningProcess, sizeof(pinPadInfo->tRunningProcess));
	buffer += sizeof(pinPadInfo->tRunningProcess);
	memcpy(buffer, &pinPadInfo->returnValue, sizeof(pinPadInfo->returnValue));

	ssize_t written = write(fd, initBuffer, len);
	if (written == -1)
		written = -errno;
	free(initBuffer);
	return written;
}

void eIDMW::readDisplayPinpadInfoArguments(int fd, void *arg)
{
	char *buffer;
	char *initBuffer;
	DlgDisplayPinpadInfoArguments *pinPadInfo = (DlgDisplayPinpadInfoArguments *)(arg);
	int len = sizeof(DlgDisplayPinpadInfoArguments);
	buffer = (char *)malloc(len);
	initBuffer = buffer;
	int sizeRead = read(fd, buffer, len);
	if(sizeRead == -1) {
		MWLOG(LEV_ERROR, MOD_DLG, "eIDMW:: Error when waiting to read");
		free(buffer);
		return;
	}
	else if(sizeRead == 1) {
		MWLOG(LEV_DEBUG, MOD_DLG, "eIDMW:: Close read");
		pinPadInfo->returnValue = DLG_OK;
		free(buffer);
		return;
	}

	memcpy(&pinPadInfo->operation, buffer, sizeof(pinPadInfo->operation));
	buffer += sizeof(pinPadInfo->operation);
	memcpy(&pinPadInfo->reader, buffer, sizeof(pinPadInfo->reader));
	buffer += sizeof(pinPadInfo->reader);
	memcpy(&pinPadInfo->usage, buffer, sizeof(pinPadInfo->usage));
	buffer += sizeof(pinPadInfo->usage);
	memcpy(&pinPadInfo->pinName, buffer, sizeof(pinPadInfo->pinName));
	buffer += sizeof(pinPadInfo->pinName);
	memcpy(&pinPadInfo->message, buffer, sizeof(pinPadInfo->message));
	buffer += sizeof(pinPadInfo->message);
	memcpy(&pinPadInfo->infoCollectorIndex, buffer, sizeof(pinPadInfo->infoCollectorIndex));
	buffer += sizeof(pinPadInfo->infoCollectorIndex);
	memcpy(&pinPadInfo->tRunningProcess, buffer, sizeof(pinPadInfo->tRunningProcess));
	buffer += sizeof(pinPadInfo->tRunningProcess);
	memcpy(&pinPadInfo->returnValue, buffer, sizeof(pinPadInfo->returnValue));

	free(initBuffer);
}

ssize_t eIDMW::writeAskInputCMDArguments(int fd, void *arg) {
	char *buffer;
	char *initBuffer;
	DlgAskInputCMDArguments *cmdArg = (DlgAskInputCMDArguments *)(arg);
	int len = sizeof(DlgAskInputCMDArguments);
	buffer = (char *)malloc(len);
	initBuffer = buffer;

	memcpy(buffer, &cmdArg->inOutId, sizeof(cmdArg->inOutId));
	buffer += sizeof(cmdArg->inOutId);
	memcpy(buffer, &cmdArg->operation, sizeof(cmdArg->operation));
	buffer += sizeof(cmdArg->operation);

	memcpy(buffer, &cmdArg->isValidateOtp, sizeof(cmdArg->isValidateOtp));
	buffer += sizeof(cmdArg->isValidateOtp);

	memcpy(buffer, &cmdArg->callbackWasCalled, sizeof(cmdArg->callbackWasCalled));
	buffer += sizeof(cmdArg->callbackWasCalled);

	memcpy(buffer, &cmdArg->Code, sizeof(cmdArg->Code));
	buffer += sizeof(cmdArg->Code);
	memcpy(buffer, &cmdArg->askForId, sizeof(cmdArg->askForId));
	buffer += sizeof(cmdArg->askForId);

	memcpy(buffer, &cmdArg->returnValue, sizeof(cmdArg->returnValue));

	ssize_t written = write(fd, initBuffer, len);
	if (written == -1)
		written = -errno;
	free(initBuffer);
	return written;
}

void eIDMW::readAskInputCMDArguments(int fd, void *arg) {
	char *buffer;
	char *initBuffer;
	DlgAskInputCMDArguments *cmdArg = (DlgAskInputCMDArguments *)(arg);
	int len = sizeof(DlgAskInputCMDArguments);
	buffer = (char *)malloc(len);
	read(fd, buffer, len);
	initBuffer = buffer;

	memcpy(&cmdArg->inOutId, buffer, sizeof(cmdArg->inOutId));
	buffer += sizeof(cmdArg->inOutId);
	memcpy(&cmdArg->operation, buffer, sizeof(cmdArg->operation));
	buffer += sizeof(cmdArg->operation);

	memcpy(&cmdArg->isValidateOtp, buffer, sizeof(cmdArg->isValidateOtp));
	buffer += sizeof(cmdArg->isValidateOtp);

	memcpy(&cmdArg->callbackWasCalled, buffer, sizeof(cmdArg->callbackWasCalled));
	buffer += sizeof(cmdArg->callbackWasCalled);

	memcpy(&cmdArg->Code, buffer, sizeof(cmdArg->Code));
	buffer += sizeof(cmdArg->Code);

	memcpy(&cmdArg->askForId, buffer, sizeof(cmdArg->askForId));
	buffer += sizeof(cmdArg->askForId);

	memcpy(&cmdArg->returnValue, buffer, sizeof(cmdArg->returnValue));

	free(initBuffer);
}

ssize_t eIDMW::writeCMDMessageArguments(int fd, void *arg) {
	char *buffer;
	char *initBuffer;
	DlgCMDMessageArguments *cmdArg = (DlgCMDMessageArguments *)(arg);
	int len = sizeof(DlgCMDMessageArguments);
	buffer = (char *)malloc(len);
	initBuffer = buffer;
	memcpy(buffer, &cmdArg->message, sizeof(cmdArg->message));
	buffer += sizeof(cmdArg->message);
	memcpy(buffer, &cmdArg->operation, sizeof(cmdArg->operation));
	buffer += sizeof(cmdArg->operation);
	memcpy(buffer, &cmdArg->type, sizeof(cmdArg->type));
	buffer += sizeof(cmdArg->type);
	memcpy(buffer, &cmdArg->returnValue, sizeof(cmdArg->returnValue));
	buffer += sizeof(cmdArg->returnValue);
	memcpy(buffer, &cmdArg->cmdMsgCollectorIndex, sizeof(cmdArg->cmdMsgCollectorIndex));
	buffer += sizeof(cmdArg->cmdMsgCollectorIndex);
	memcpy(buffer, &cmdArg->tRunningProcess, sizeof(cmdArg->tRunningProcess));

	ssize_t written = write(fd, initBuffer, len);
	if (written == -1)
		written = -errno;
	free(initBuffer);
	return written;
}

ssize_t eIDMW::writeDlgPickDeviceArguments(int fd, void *arg)
{
	char *buffer;
	char *initBuffer;
	DlgPickDeviceArguments *dlgArg = (DlgPickDeviceArguments *)(arg);
	int len = sizeof(DlgPickDeviceArguments);
	buffer = (char *)malloc(len);
	initBuffer = buffer;
	memcpy(buffer, &dlgArg->outDevice, sizeof(dlgArg->outDevice));
	buffer += sizeof(dlgArg->outDevice);
	memcpy(buffer, &dlgArg->returnValue, sizeof(dlgArg->returnValue));
	ssize_t written = write(fd, initBuffer, len);
	if (written == -1)
		written = -errno;
	free(initBuffer);
	return written;
}

void eIDMW::readDlgPickDeviceArguments(int fd, void *arg)
{
	char *buffer;
	char *initBuffer;
	DlgPickDeviceArguments *dlgArg = (DlgPickDeviceArguments *)(arg);
	int len = sizeof(DlgPickDeviceArguments);
	buffer = (char *)malloc(len);
	read(fd, buffer, len);
	initBuffer = buffer;
	memcpy(&dlgArg->outDevice, buffer, sizeof(dlgArg->outDevice));
	buffer += sizeof(dlgArg->outDevice);
	memcpy(&dlgArg->returnValue, buffer, sizeof(dlgArg->returnValue));
	free(initBuffer);
}

void eIDMW::readCMDMessageArguments(int fd, void *arg) {
	char *buffer;
	char *initBuffer;
	DlgCMDMessageArguments *cmdArg = (DlgCMDMessageArguments *)(arg);
	int len = sizeof(DlgCMDMessageArguments);
	buffer = (char *)malloc(len);
	int sizeRead = read(fd, buffer, len);
	if(sizeRead == -1) {
		MWLOG(LEV_DEBUG, MOD_DLG, "%s Error when waiting to read", __FUNCTION__);
		free(buffer);
		return;
	}
	else if(sizeRead == 1) {
		MWLOG(LEV_DEBUG, MOD_DLG, "%s Close read", __FUNCTION__);
		cmdArg->returnValue = DLG_OK;
		free(buffer);
		return;
	}
	initBuffer = buffer;

	memcpy(&cmdArg->message, buffer, sizeof(cmdArg->message));
	buffer += sizeof(cmdArg->message);
	memcpy(&cmdArg->operation, buffer, sizeof(cmdArg->operation));
	buffer += sizeof(cmdArg->operation);
	memcpy(&cmdArg->type, buffer, sizeof(cmdArg->type));
	buffer += sizeof(cmdArg->type);
	memcpy(&cmdArg->returnValue, buffer, sizeof(cmdArg->returnValue));
	buffer += sizeof(cmdArg->returnValue);
	memcpy(&cmdArg->cmdMsgCollectorIndex, buffer, sizeof(cmdArg->cmdMsgCollectorIndex));
	buffer += sizeof(cmdArg->cmdMsgCollectorIndex);
	memcpy(&cmdArg->tRunningProcess, buffer, sizeof(cmdArg->tRunningProcess));
	free(initBuffer);
}

DLGS_EXPORT DlgRet eIDMW::DlgAskPin(DlgPinOperation operation, DlgPinUsage usage, const wchar_t *wsPinName,
									DlgPinInfo pinInfo, wchar_t *wsPin, unsigned long ulPinBufferLen,
									void *wndGeometry) {
	DlgRet lRet = DLG_CANCEL;

	DlgAskPINArguments oData;

	try {
		oData.operation = operation;
		oData.usage = usage;
		wcscpy_s(oData.pinName, sizeof(oData.pinName) / sizeof(wchar_t), wsPinName);
		oData.pinInfo = pinInfo;
		wcscpy_s(oData.pin, sizeof(oData.pin) / sizeof(wchar_t), wsPin);

		CallQTServerPipe(DLG_ASK_PIN, readAskPinArguments, writeAskPinArguments, (void *)&oData, wndGeometry);
		lRet = oData.returnValue;

		if (lRet == DLG_OK) {
			wcscpy_s(wsPin, ulPinBufferLen, oData.pin);
		}
	} catch (...) {

		return DLG_ERR;
	}
	return lRet;
}

DLGS_EXPORT DlgRet eIDMW::DlgAskPins(DlgPinOperation operation, DlgPinUsage usage, const wchar_t *wsPinName,
									 DlgPinInfo pin1Info, wchar_t *wsPin1, unsigned long ulPin1BufferLen,
									 DlgPinInfo pin2Info, wchar_t *wsPin2, unsigned long ulPin2BufferLen,
									 void *wndGeometry) {

	DlgRet lRet = DLG_CANCEL;

	DlgAskPINsArguments oData;

	try {
		oData.operation = operation;
		oData.usage = usage;
		wcscpy_s(oData.pinName, sizeof(oData.pinName) / sizeof(wchar_t), wsPinName);
		oData.pin1Info = pin1Info;
		oData.pin2Info = pin2Info;
		wcscpy_s(oData.pin1, sizeof(oData.pin1) / sizeof(wchar_t), wsPin1);
		wcscpy_s(oData.pin2, sizeof(oData.pin2) / sizeof(wchar_t), wsPin2);
		CallQTServerPipe(DLG_ASK_PINS, readAskPinsArguments, writeAskPinsArguments, (void *)&oData, wndGeometry);
		lRet = oData.returnValue;

		if (lRet == DLG_OK) {
			wcscpy_s(wsPin1, ulPin1BufferLen, oData.pin1);
			wcscpy_s(wsPin2, ulPin2BufferLen, oData.pin2);
		}

	} catch (...) {
		return DLG_ERR;
	}
	return lRet;
}

DLGS_EXPORT DlgRet eIDMW::DlgBadPin(DlgPinUsage usage, const wchar_t *wsPinName, unsigned long ulRemainingTries,
									void *wndGeometry) {
	DlgRet lRet = DLG_CANCEL;

	DlgBadPinArguments oData;

	try {
		oData.usage = usage;
		wcscpy_s(oData.pinName, sizeof(oData.pinName) / sizeof(wchar_t), wsPinName);
		oData.ulRemainingTries = ulRemainingTries;
		CallQTServerPipe(DLG_BAD_PIN, readBadPinArguments, writeBadPinArguments, (void *)&oData, wndGeometry);
		lRet = oData.returnValue;

	} catch (...) {

		return DLG_ERR;
	}
	return lRet;
}

DLGS_EXPORT DlgRet eIDMW::DlgDisplayPinpadInfo(DlgPinOperation operation, const wchar_t *wsReader, DlgPinUsage usage,
											   const wchar_t *wsPinName, const wchar_t *wsMessage,
											   unsigned long *pulHandle, void *wndGeometry) {
	DlgRet lRet = DLG_CANCEL;

	DlgDisplayPinpadInfoArguments oData;
	int pipe1[2]; // parent -> child
	int pipe2[2]; // child -> parent

	try {
		MWLOG(LEV_DEBUG, MOD_DLG, "  eIDMW::DlgDisplayPinpadInfo called");


		oData.operation = operation;
		wcscpy_s(oData.reader, sizeof(oData.reader) / sizeof(wchar_t), wsReader);
		oData.usage = usage;
		wcscpy_s(oData.pinName, sizeof(oData.pinName) / sizeof(wchar_t), wsPinName);
		wcscpy_s(oData.message, sizeof(oData.message) / sizeof(wchar_t), wsMessage);
		unsigned long ulCollectorIndex;
		{
			std::lock_guard<std::mutex> lock(dlgPinPadInfoCollectorMutex);
			ulCollectorIndex = ++dlgPinPadInfoCollectorIndex;
		}
		oData.infoCollectorIndex = ulCollectorIndex;

		std::string csServerPath = STRINGIFY(EIDMW_PREFIX) "/bin/";
#ifdef __APPLE__
		csServerPath += "pteiddialogsQTsrv.app/Contents/MacOS/pteiddialogsQTsrv";
#else
		csServerPath += csServerName;
#endif

		if (access(csServerPath.c_str(), X_OK) != 0) {
			MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::DlgDisplayPinpadInfo Dialog executable not found at %s error: %s",
				  csServerPath.c_str(), strerror(errno));
			return DLG_ERR;
		}

		int firstPipeResult = pipe(pipe1);
		if (firstPipeResult == -1) {
			MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::DlgDisplayPinpadInfo Failed to open the first pipe error: %s",
				  strerror(errno));
			return DLG_ERR;
		}
		int secondPipeResult = pipe(pipe2);
		if (secondPipeResult == -1) {
			MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::DlgDisplayPinpadInfo Failed to open the second pipe error: %s",
				  strerror(errno));
			return DLG_ERR;
		}
		pid_t pid = fork();
		if (pid == 0) {
			char indexBuff[2];
			char pipe1Buff[10];
			char pipe2Buff[10];
			snprintf(indexBuff, sizeof(indexBuff), "%d", DLG_DISPLAY_PINPAD_INFO);

			snprintf(pipe1Buff, sizeof(pipe1Buff), "%d", pipe1[0]);
			snprintf(pipe2Buff, sizeof(pipe2Buff), "%d", pipe2[1]);

			int resultExec = execl(csServerPath.c_str(), csServerPath.c_str(), indexBuff, pipe1Buff, pipe2Buff, NULL);
			if(resultExec == -1) {
				MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::DlgDisplayPinpadInfo Failed to execute dialog executable error: %s",
					  strerror(errno));
				_exit(-1);
			}
			_exit(0);

		}
		else if(pid == -1) {
			MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::DlgDisplayPinpadInfo Failed to create a new process error: %s",
				  strerror(errno));
			throw CMWEXCEPTION(EIDMW_ERR_UNKNOWN);
		}
		else {
			oData.tRunningProcess = pid;
			writeDialogArguments(writeDisplayPinpadInfoArguments, pipe1[1], (void*)&oData);
			DlgRunningProc *ptRunningProc = new DlgRunningProc();

			ptRunningProc->tRunningProcess = oData.tRunningProcess;
			ptRunningProc->pipe2 = pipe2;

			{
				std::lock_guard<std::mutex> lock(dlgPinPadInfoCollectorMutex);
				dlgPinPadInfoCollector[ulCollectorIndex] = ptRunningProc;
			}

			if (pulHandle)
				*pulHandle = ulCollectorIndex;

			readDisplayPinpadInfoArguments(pipe2[0], (void*)&oData);

			{
				std::lock_guard<std::mutex> lock(dlgPinPadInfoCollectorMutex);
				dlgPinPadInfoCollector.erase(ulCollectorIndex);
			}
			delete ptRunningProc;

			lRet = oData.returnValue;
			close(pipe1[0]);
			close(pipe1[1]);
			close(pipe2[0]);
			close(pipe2[1]);
			waitpid(pid, nullptr, 0);

			if (lRet != DLG_OK) {
				throw CMWEXCEPTION(EIDMW_ERR_UNKNOWN);
			}
		}


		// for the killing need to store:
		// - the shared memory area to be released (unique with the filename?)
		// - the child process ID
		// - the handle (because the user will use it)

	} catch (...) {
		MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::DlgDisplayPinpadInfo failed");
		close(pipe1[0]);
		close(pipe1[1]);
		close(pipe2[0]);
		close(pipe2[1]);

		return DLG_ERR;
	}
	return lRet;
}

DLGS_EXPORT void eIDMW::DlgClosePinpadInfo(unsigned long ulHandle) {
	pid_t dlgPid;
	{
		std::lock_guard<std::mutex> lock(dlgPinPadInfoCollectorMutex);

		// check if we have this handle
		std::map<unsigned long, DlgRunningProc *>::iterator pIt = dlgPinPadInfoCollector.find(ulHandle);
		if (pIt == dlgPinPadInfoCollector.end())
			return;

		dlgPid = pIt->second->tRunningProcess;

		// check if the process is still running
		// and send SIGINT if so
		if (kill(dlgPid, 0)) {
			MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::DlgClosePinpadInfo sent signal 0 to proc %d : Error %s ", dlgPid,
				  strerror(errno));
			throw CMWEXCEPTION(EIDMW_ERR_UNKNOWN);
		}

		MWLOG(LEV_DEBUG, MOD_DLG, "  eIDMW::DlgClosePinpadInfo :  sending kill signal to process %d", dlgPid);

		if (kill(dlgPid, SIGINT)) {
			MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::DlgClosePinpadInfo sent signal SIGINT to proc %d Error: %s ", dlgPid,
				  strerror(errno));
			throw CMWEXCEPTION(EIDMW_ERR_UNKNOWN);
		}

		// Wake up the DlgDisplayPinpadInfo() thread blocked reading the dialog result
		write(pIt->second->pipe2[1], "1", 1);
	}

	waitpid(dlgPid, nullptr, 0);
}

DLGS_EXPORT DlgRet eIDMW::DlgAskInputCMD(DlgCmdOperation operation, bool isValidateOtp, wchar_t *csOutCode,
										 unsigned long ulOutCodeBufferLen, wchar_t *csInOutId, unsigned long ulOutIdLen,
										 const wchar_t *csUserName, unsigned long ulUserNameBufferLen,
										 std::function<void(void)> *fSendSmsCallback) {
	MWLOG(LEV_DEBUG, MOD_DLG, "  eIDMW::DlgAskInputCMD called");
	DlgRet lRet = DLG_CANCEL;

	DlgAskInputCMDArguments oData;

	try {
		oData.isValidateOtp = isValidateOtp;
		oData.operation = operation;
		oData.askForId = ulOutIdLen != 0;

		if (isValidateOtp) {
			wcsncpy(oData.inOutId, csInOutId, sizeof(oData.inOutId) / sizeof(wchar_t));
		} else {
			// Cached mobile number for CMD PIN dialog
			wcsncpy(oData.inOutId, csInOutId, ulOutIdLen);
		}

		CallQTServerPipe(DLG_ASK_CMD_INPUT, readAskInputCMDArguments, writeAskInputCMDArguments, (void *)&oData);
		lRet = oData.returnValue;

		/* If the callback button to send the sms was pressed, call callback and reopen the dialog.
		  callbackWasCalled in oData is set to true to disable the button. */
		if (oData.returnValue == DLG_CALLBACK) {
			(*fSendSmsCallback)();
			oData.callbackWasCalled = true;
			oData.returnValue = DLG_CANCEL;
			CallQTServerPipe(DLG_ASK_CMD_INPUT, readAskInputCMDArguments, writeAskInputCMDArguments, (void *)&oData);
			lRet = oData.returnValue;
		}

		if (lRet == DLG_OK) {
			if (!isValidateOtp) {
				wcscpy_s(csInOutId, ulOutIdLen, oData.inOutId);
			}

			wcscpy_s(csOutCode, ulOutCodeBufferLen, oData.Code);
		}
	} catch (...) {
		return DLG_ERR;
	}
	return lRet;
}

DLGS_EXPORT DlgRet eIDMW::DlgPickDevice(DlgDevice *outDevice) {
	MWLOG(LEV_DEBUG, MOD_DLG, "  eIDMW::DlgPickDevice called");
	DlgRet lRet = DLG_CANCEL;

	DlgPickDeviceArguments oData;

	try {
		CallQTServerPipe(DLG_PICK_DEVICE, readDlgPickDeviceArguments, writeDlgPickDeviceArguments, (void *)&oData);
		lRet = oData.returnValue;
		if (lRet == DLG_OK) {
			*outDevice = oData.outDevice;
		}

	} catch (...) {

		return DLG_ERR;
	}
	return lRet;
}

DLGS_EXPORT DlgRet eIDMW::DlgCMDMessage(DlgCmdOperation operation, DlgCmdMsgType type, bool isOtp,
										unsigned long *pulHandle) {
	const wchar_t *message = NULL;
	if (isOtp) {
		message = GETSTRING_DLG(SendingOtp);
	} else {
		message = GETSTRING_DLG(ConnectingWithServer);
	}
	return DlgCMDMessage(operation, type, message, pulHandle);
}

DLGS_EXPORT DlgRet eIDMW::DlgCMDMessage(DlgCmdOperation operation, DlgCmdMsgType type, const wchar_t *message,
										unsigned long *pulHandle) {
	MWLOG(LEV_DEBUG, MOD_DLG, "  eIDMW::DlgCMDMessage called");
	DlgRet lRet = DLG_CANCEL;

	DlgCMDMessageArguments oCmdMessageData;

	int pipe1[2]; // parent -> child
	int pipe2[2]; // child -> parent
	try {
		oCmdMessageData.type = type;
		oCmdMessageData.operation = operation;
		wcscpy_s(oCmdMessageData.message, sizeof(oCmdMessageData.message) / sizeof(wchar_t), message);
		unsigned long ulCollectorIndex;
		{
			std::lock_guard<std::mutex> lock(dlgCMDMsgCollectorMutex);
			ulCollectorIndex = ++dlgCMDMsgCollectorIndex;
		}
		oCmdMessageData.cmdMsgCollectorIndex = ulCollectorIndex;

		std::string csServerPath = STRINGIFY(EIDMW_PREFIX) "/bin/";
#ifdef __APPLE__
		csServerPath += "pteiddialogsQTsrv.app/Contents/MacOS/pteiddialogsQTsrv";
#else
		csServerPath += csServerName;
#endif

		if (access(csServerPath.c_str(), X_OK) != 0) {
			MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::DlgCMDMessage Dialog executable not found at %s error: %s",
				  csServerPath.c_str(), strerror(errno));
			return DLG_ERR;
		}

		int firstPipeResult = pipe(pipe1);
		if (firstPipeResult == -1) {
			MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::DlgCMDMessage Failed to open the first pipe error: %s",
				  strerror(errno));
			return DLG_ERR;
		}
		int secondPipeResult = pipe(pipe2);
		if (secondPipeResult == -1) {
			MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::DlgCMDMessage Failed to open the second pipe error: %s",
				  strerror(errno));
			return DLG_ERR;
		}
		pid_t pid = fork();
		if (pid == 0) {
			char indexBuff[2];
			char pipe1Buff[10];
			char pipe2Buff[10];
			snprintf(indexBuff, sizeof(indexBuff), "%d", DLG_CMD_MSG);

			snprintf(pipe1Buff, sizeof(pipe1Buff), "%d", pipe1[0]);
			snprintf(pipe2Buff, sizeof(pipe2Buff), "%d", pipe2[1]);

			int resultExec = execl(csServerPath.c_str(), csServerPath.c_str(), indexBuff, pipe1Buff, pipe2Buff, NULL);
			if(resultExec == -1) {
				MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::DlgCMDMessage Failed to execute dialog executable error: %s",
					  strerror(errno));
				_exit(-1);
			}
			_exit(0);
		}
		else if(pid == -1) {
			MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::DlgCMDMessage Failed to create a new process error: %s",
				  strerror(errno));
			throw CMWEXCEPTION(EIDMW_ERR_UNKNOWN);
		}
		else {
			oCmdMessageData.tRunningProcess = pid;
			writeDialogArguments(writeCMDMessageArguments, pipe1[1], (void*)&oCmdMessageData);


			DlgRunningProc *ptRunningProc = new DlgRunningProc();

			ptRunningProc->tRunningProcess = oCmdMessageData.tRunningProcess;
			ptRunningProc->pipe2 = pipe2;

			{
				std::lock_guard<std::mutex> lock(dlgCMDMsgCollectorMutex);
				dlgCMDMsgCollector[ulCollectorIndex] = ptRunningProc;
			}

			if (pulHandle)
				*pulHandle = ulCollectorIndex;

			readCMDMessageArguments(pipe2[0], (void*)&oCmdMessageData);

			{
				std::lock_guard<std::mutex> lock(dlgCMDMsgCollectorMutex);
				dlgCMDMsgCollector.erase(ulCollectorIndex);
			}
			delete ptRunningProc;

			lRet = oCmdMessageData.returnValue;
			close(pipe1[0]);
			close(pipe1[1]);
			close(pipe2[0]);
			close(pipe2[1]);
			waitpid(pid, nullptr, 0);
		}
	} catch (...) {

		MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::DlgCMDMessage failed");
		close(pipe1[0]);
		close(pipe1[1]);
		close(pipe2[0]);
		close(pipe2[1]);
		return DLG_ERR;
	}

	return lRet;
}

DLGS_EXPORT void eIDMW::DlgCloseCMDMessage(unsigned long ulHandle) {
	MWLOG(LEV_DEBUG, MOD_DLG, "DlgCloseCMDMessage() called: handle=%lu", ulHandle);
	pid_t dlgPid;
	{
		std::lock_guard<std::mutex> lock(dlgCMDMsgCollectorMutex);

		// check if we have this handle
		std::map<unsigned long, DlgRunningProc *>::iterator pIt = dlgCMDMsgCollector.find(ulHandle);
		if (pIt == dlgCMDMsgCollector.end())
			return;

		dlgPid = pIt->second->tRunningProcess;

		// check if the process is still running
		// and send SIGINT if so
		if (kill(dlgPid, 0)) {
			MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::DlgCloseCMDMessage sent signal 0 to proc %d : Error %s ", dlgPid,
				  strerror(errno));
			throw CMWEXCEPTION(EIDMW_ERR_UNKNOWN);
		}

		MWLOG(LEV_DEBUG, MOD_DLG, "  eIDMW::DlgCloseCMDMessage :  sending kill signal to process %d pipe2 : %d", dlgPid,
			  pIt->second->pipe2[1]);

		if (kill(dlgPid, SIGINT)) {
			MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::DlgCloseCMDMessage sent signal SIGINT to proc %d Error: %s ", dlgPid,
				  strerror(errno));
			throw CMWEXCEPTION(EIDMW_ERR_UNKNOWN);
		}

		// Wake up the DlgCMDMessage() thread blocked reading the dialog result
		write(pIt->second->pipe2[1], "1", 1);
	}

	waitpid(dlgPid, nullptr, 0);
}

DLGS_EXPORT void eIDMW::DlgCloseAskInputCMD() {
	// If the current_dlg_pid is different than 0
	if (current_dlg_pid != 0) {
		// If the process is running
		if (!kill(current_dlg_pid, 0)) {
			// Kills the process
			kill(current_dlg_pid, SIGINT);
			waitpid(current_dlg_pid, nullptr, 0);
		}
	}
}

/***************************
 *       Helper Functions
 ***************************/

void eIDMW::CallQTServerPipe(const DlgFunctionIndex index, readArgument readFunc, writeArgument writeFunc, void *args,
							 void *wndGeometry) {
	Type_WndGeometry *pWndGeometry = (Type_WndGeometry *)wndGeometry;

	std::string csServerPath = STRINGIFY(EIDMW_PREFIX) "/bin/";
#ifdef __APPLE__
	csServerPath += "pteiddialogsQTsrv.app/Contents/MacOS/pteiddialogsQTsrv";
#else
	csServerPath += csServerName;
#endif

	// Fail early if the dialog server is missing, otherwise the parent blocks forever reading from the pipe
	if (access(csServerPath.c_str(), X_OK) != 0) {
		MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::CallQTServerPipe Dialog executable not found at %s error: %s",
			  csServerPath.c_str(), strerror(errno));
		throw CMWEXCEPTION(EIDMW_ERR_UNKNOWN);
	}

	int pipe1[2]; // parent -> child
	int pipe2[2]; // child -> parent

	int firstPipeResult = pipe(pipe1);
	if (firstPipeResult == -1) {
		MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::CallQTServerPipe Failed to launch the first pipe error: %s",
			  strerror(errno));
		return;
	}
	int secondPipeResult = pipe(pipe2);
	if (secondPipeResult == -1) {
		MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::CallQTServerPipe Failed to launch the second pipe error: %s",
			  strerror(errno));
		return;
	}
	pid_t pid = fork();
	if (pid == 0) {
		char indexBuff[2];
		char pipe1Buff[10];
		char pipe2Buff[10];
		snprintf(indexBuff, sizeof(indexBuff), "%d", index);

		snprintf(pipe1Buff, sizeof(pipe1Buff), "%d", pipe1[0]);
		snprintf(pipe2Buff, sizeof(pipe2Buff), "%d", pipe2[1]);

		int resultExec = execl(csServerPath.c_str(), csServerPath.c_str(), indexBuff, pipe1Buff, pipe2Buff, NULL);
		if(resultExec == -1) {
			MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::CallQTServerPipe Failed to execute dialog executable error: %s",
				  strerror(errno));
			_exit(-1);
		}

		_exit(0);
	} else if (pid == -1) {
		MWLOG(LEV_ERROR, MOD_DLG, "  eIDMW::CallQTServerPipe Failed to create a new process error: %s",
			  strerror(errno));
		close(pipe1[0]);
		close(pipe1[1]);
		close(pipe2[0]);
		close(pipe2[1]);
	} else {
		current_dlg_pid = pid;
		writeDialogArguments(writeFunc, pipe1[1], args);
		readFunc(pipe2[0], args);
		close(pipe1[0]);
		close(pipe1[1]);
		close(pipe2[0]);
		close(pipe2[1]);
		current_dlg_pid = 0;
		waitpid(pid, nullptr, 0);
	}
}

bool eIDMW::getWndCenterPos(Type_WndGeometry *pWndGeometry, int desktop_width, int desktop_height, int wnd_width,
							int wnd_height, Type_WndGeometry *outWndGeometry) {

	if (outWndGeometry == NULL || pWndGeometry == NULL)
		return false;
	if ((desktop_width < 0) || (desktop_height < 0) || (wnd_width < 0) || (wnd_height < 0))
		return false;

	memset(outWndGeometry, -1, sizeof(Type_WndGeometry));

	outWndGeometry->x = pWndGeometry->x + ((pWndGeometry->width - wnd_width) / 2);
	outWndGeometry->y = pWndGeometry->y + ((pWndGeometry->height - wnd_height) / 2);

	if (outWndGeometry->x < 0 || outWndGeometry->x > desktop_width)
		return false;
	if (outWndGeometry->y < 0 || outWndGeometry->y > desktop_height)
		return false;

	return true;
}
