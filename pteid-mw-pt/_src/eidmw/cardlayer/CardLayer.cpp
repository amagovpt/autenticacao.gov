/* ****************************************************************************

 * eID Middleware Project.
 * Copyright (C) 2008-2009 FedICT.
 * Copyright (C) 2019 Caixa Magica Software.
 * Copyright (C) 2011 Vasco Silva - <vasco.silva@caixamagica.pt>
 * Copyright (C) 2018 André Guerreiro - <aguerreiro1985@gmail.com>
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
#include "CardLayer.h"
#include "Cache.h"
#include "Context.h"
#include "PCSC.h"
#include "Log.h"

#include <memory>

namespace eIDMW {

CCardLayer::CCardLayer(void) : m_contextVec(MAX_READERS) {
	m_ulReaderCount = 0;
	for (unsigned long i = 0; i < MAX_READERS; i++)
		m_tpReaders[i] = NULL;

#ifdef __USE_PCSC__
	m_cardInterface = std::make_shared<CPCSC>();
	m_isCardInterfacePCSC = true;
#else
	MWLOG(LEV_ERROR, MOD_CAL, "CCardLayer: no card interface available. SDK compiled without PCSC support (USE_PCSC=OFF)");
	throw CMWEXCEPTION(EIDMW_ERR_NOT_SUPPORTED);
#endif
}

CCardLayer::CCardLayer(const PTEID_CardInterfaceCallbacks *callbacks) : m_contextVec(MAX_READERS) {
	m_ulReaderCount = 0;
	for (unsigned long i = 0; i < MAX_READERS; i++)
		m_tpReaders[i] = NULL;

	if (callbacks) {
		m_cardInterface = std::make_shared<ExternalCardInterface>(callbacks);
	} else {
#ifdef __USE_PCSC__
		m_cardInterface = std::make_shared<CPCSC>();
#endif
	}
	m_isCardInterfacePCSC = (callbacks == NULL);
}

CCardLayer::~CCardLayer(void) {
	for (unsigned long i = 0; i < MAX_READERS; i++) {
		if (m_tpReaders[i] != NULL) {
			delete m_tpReaders[i];
			m_tpReaders[i] = NULL;
		}
	}
}

DlgPinOperation PinOperation2Dlg(tPinOperation operation) {
	switch (operation) {
	case PIN_OP_CHANGE:
		return DLG_PIN_OP_CHANGE;
		// We ignore the RESET with no change case for now
	case PIN_OP_RESET:
		return DLG_PIN_OP_UNBLOCK_CHANGE;
	case PIN_OP_RESET_NO_PUK:
		return DLG_PIN_OP_UNBLOCK_CHANGE_NO_PUK;
	default:
		return DLG_PIN_OP_VERIFY;
	}
}

void CCardLayer::ForceRelease(void) { m_cardInterface->ReleaseContext(); }

/**
 * This is something you typically do just once, unless you
 * want to check if new readers were inserted/removed.
 * Note: PKCS#11 assumes that the number of readers never
 * change, so you have to call this function only in
 * C_GetSlotList().
 */
CReadersInfo CCardLayer::ListReaders() {
	CReadersInfo theReadersInfo;
	CByteArray oReaders;

	// Do an SCardEstablishContext() if not done yet
	try {
		m_cardInterface->EstablishContext();
		oReaders = m_cardInterface->ListReaders();
	} catch (CMWException &e) {
		unsigned long err = e.GetError();
		if (err == EIDMW_ERR_NO_READER)
			return theReadersInfo;

		throw;
	}

	theReadersInfo = CReadersInfo(m_cardInterface.get(), oReaders);

	if (oReaders.Size() != 0) {
		m_szDefaultReaderName = (char *)oReaders.GetBytes();
	}

	return theReadersInfo;
}

CReader &CCardLayer::getReader(const std::string &csReaderName) {
	// Do an SCardEstablishContext() if not done yet
	m_cardInterface->EstablishContext();

	CReader *pRet = NULL;

	// If csReaderName == "", take the default (= first found) reader name
	const std::string *pcsReaderName = (csReaderName.size() == 0) ? GetDefaultReader() : &csReaderName;
	if (pcsReaderName->size() == 0)
		throw CMWEXCEPTION(EIDMW_ERR_NO_READER);

	// std::cout << "pcsReaderName = " << *pcsReaderName <<"\n";

	// First check if the reader doesn't exist already
	for (unsigned long i = 0; i < MAX_READERS; i++) {
		if (m_tpReaders[i] != NULL) {
			// std::cout <<"...Readerx: " <<m_tpReaders[i]->GetReaderName() << "\n";
			if (m_tpReaders[i]->GetReaderName() == *pcsReaderName) {
				pRet = m_tpReaders[i];
				break;
			}
		}
	}

	// No CReader object for this readername -> make one
	if (pRet == NULL) {
		for (unsigned long i = 0; i < MAX_READERS; i++) {
			if (m_tpReaders[i] == NULL) {
#ifdef __USE_PCSC__
				//For PCSC option create a new CPCSC context so that internally we keep one SCARDCONTEXT per-reader
				std::unique_ptr<CContext> contextReader = m_isCardInterfacePCSC ? std::make_unique<CContext>(std::make_shared<CPCSC>()) :
					                                     std::make_unique<CContext>(m_cardInterface);
#else
				std::unique_ptr<CContext> contextReader = std::make_unique<CContext>(m_cardInterface);
#endif
				pRet = new CReader(*pcsReaderName, contextReader.get());
				m_contextVec.push_back(std::move(contextReader));
				m_tpReaders[i] = pRet;
				break;
			}
		}
	}

	// No room in m_tpReaders -> throw an exception
	if (pRet == NULL) {
		throw CMWEXCEPTION(EIDMW_ERR_LIMIT);
	}

	return *pRet;
}

std::string *CCardLayer::GetDefaultReader() {
	std::string *pRet = &m_szDefaultReaderName;

	if (m_szDefaultReaderName.size() == 0) {
		CByteArray csReaders = m_cardInterface->ListReaders();
		if (csReaders.Size() != 0)
			m_szDefaultReaderName = (char *)csReaders.GetBytes();
	}

	return pRet;
}

bool CCardLayer::DeleteFromCache(const std::string &csSerialNr) { return CCache::Delete(csSerialNr); }

} // namespace eIDMW
