/*
 * MiniAppleKeyStore: a stand-in for Apple's AppleKeyStore (the kernel side of the keybag,
 * which on real hardware talks to the Secure Enclave), as seen by MobileKeyBag.framework
 * and libaks.
 *
 * The passcode and the lock are PasscodeState.cpp's. No keys exist here. The keychain (securityd) gives every item a key of its own and
 * has it wrapped by the key of the item's protection class (kAKSWrapKey) before it stores it, and
 * unwrapped (kAKSUnwrapKey) to read the item: that is answered, so that the keychain works -- but
 * with nothing secret to wrap with, the "wrapping" is a reversible transformation and protects
 * nothing. The keychain lives in /private/var, in memory, and is gone at the next start -- unless
 * the data volume is kept in the phone's flash (userland/init/var_store.c) and the keychain with it, which
 * var_store does only when asked (var_store_keychain=1): then whoever reads the flash reads every
 * item, as good as in plaintext. The passcode-only class is refused, as on a device without a
 * passcode.
 * Requests that would need real keys or bags otherwise (creating or loading bags, keys kept in the
 * key store) are refused, logged once.
 *
 * The protocol was worked out from the user-space side of Darwin 16.5: selectors, and the
 * DER-encoded answers ("SET of SEQUENCE { UTF8String key, INTEGER value }").
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <sys/systm.h>
#include <sys/proc.h>

#include "MiniDrivers.h"
#include "PasscodeState.h"

enum {
	kAKSOpenCheck           = 0x00,
	kAKSSaveBag             = 0x03,         /* in: handle; out: the bag, for keybagd to keep */
	kAKSUnloadBag           = 0x04,
	kAKSSetSystem           = 0x05,
	kAKSLockBag             = 0x0d,
	kAKSChangeSecret        = 0x0f,         /* PasscodeState.cpp, passcodeChange; out: a new bag's handle */
	kAKSVerifyPassword      = 0x2a,
	kAKSChangeSecretEnd     = 0x69,
	kAKSGetLockState        = 0x07,         /* in: handle; out: state flags */
	kAKSLockDevice          = 0x08,
	kAKSUnlockDevice        = 0x09,
	kAKSWrapKey             = 0x0a,         /* in: handle, class; a key; out: the class, the key wrapped */
	kAKSUnwrapKey           = 0x0b,         /* in: handle, class; a wrapped key; out: the key */
	kAKSUnlockBag           = 0x0c,
	kAKSGetSystem           = 0x0e,         /* out: the handle of the system keybag */
	kAKSGetDeviceState      = 0x11,         /* in: handle; out: DER */
	kAKSGetBagUUID          = 0x17,         /* out: 16 bytes */
	kAKSAssertHold          = 0x1a,
	kAKSAssertDrop          = 0x1b,
	kAKSGetConfiguration    = 0x1f,         /* in: handle; out: DER (a big buffer, so out of line) */
	kAKSLockDeviceNow       = 0x20,
	kAKSGetExtendedState    = 0x23,         /* as kAKSGetDeviceState */
	kAKSGeneration          = 0x28,
	kAKSAssertPromote       = 0x64,
	kAKSAssertConsume       = 0x65,
	kAKSNotifyStateSet      = 0x66,         /* "the first-unlock notification has been posted" */
	kAKSNotifyStateIsSet    = 0x67,
	kAKSPrewarm             = 0x73,
};

/*
 * The protection classes, numbered as libaks numbers them (key_class_ak = 6, ck, dk, aku, cku, dku, akpu:
 * Security's SecKeybagSupport.h): the last, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly, is wrapped by a
 * key only a passcode makes, and there is none.
 */
#define kAKSClassPasscodeOnly   12

#define kAKSNewBag              1       /* the handle a changed passcode comes with: keybagd wants another than the system's, 0 */

static bool
proc_suser_self(void)
{
	return proc_suser(current_proc()) == 0;
}

static uint64_t gAKSLogged[4];          /* selectors already reported */
static bool     gAKSNotifyState;

/* Append SEQUENCE { UTF8String key, INTEGER value } for a value below 32768; returns the new length. */
static size_t
derPut(uint8_t * buf, size_t length, const char * key, uint32_t value)
{
	size_t keyLength = strlen(key);
	const uint8_t size = value < 128 ? 1 : 2;

	buf[length++] = 0x30;
	buf[length++] = (uint8_t) (keyLength + 4 + size);
	buf[length++] = 0x0c;
	buf[length++] = (uint8_t) keyLength;
	memcpy(buf + length, key, keyLength);
	length += keyLength;
	buf[length++] = 0x02;
	buf[length++] = size;
	if (size == 2) {
		buf[length++] = (uint8_t) (value >> 8);
	}
	buf[length++] = (uint8_t) value;
	return length;
}

/* The answer to "device state" */
static size_t
deviceState(uint8_t * buf)
{
	size_t length = 2;
	PasscodeView view;

	passcodeView(&view);
	length = derPut(buf, length, "sb", (uint32_t) MIN(view.backoff, 32767u));       /* backoff */
	length = derPut(buf, length, "sr", 0);
	length = derPut(buf, length, "ss", view.bits);
	length = derPut(buf, length, "sas", 0);         /* assertion set */
	length = derPut(buf, length, "sfa", view.failed);         /* failed attempts */
	length = derPut(buf, length, "sgs", 0);         /* generation state */
	length = derPut(buf, length, "sls", view.lockState);
	length = derPut(buf, length, "sgpe", 0);        /* grace period enabled */
	length = derPut(buf, length, "srcd", 0);        /* recovery countdown */
	buf[0] = 0x31;
	buf[1] = (uint8_t) (length - 2);
	return length;
}

static size_t
configuration(uint8_t * buf)
{
	size_t length = 2;

	length = derPut(buf, length, "bd", 0);          /* backoff delay */
	length = derPut(buf, length, "gp", 0);          /* grace period */
	length = derPut(buf, length, "mua", 10);        /* maximum unlock attempts */
	buf[0] = 0x31;
	buf[1] = (uint8_t) (length - 2);
	return length;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class AppleKeyStore : public IOService
{
	OSDeclareDefaultStructors(AppleKeyStore);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleKeyStore, IOService);

bool
AppleKeyStore::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	passcodeStart(this);
	setProperty(kIOUserClientClassKey, "AppleKeyStoreUserClient");
	setName("AppleKeyStore");
	registerService();
	return true;
}

class AppleKeyStoreUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleKeyStoreUserClient);

	static IOReturn answer(IOExternalMethodArguments * args, const uint8_t * bytes, size_t length);

public:
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
private:
	IOReturn method(uint32_t selector, IOExternalMethodArguments * args);
};

OSDefineMetaClassAndStructors(AppleKeyStoreUserClient, IOUserClient);

IOReturn
AppleKeyStoreUserClient::clientClose(void)
{
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

/* keybagd asks to be told about keys to back up and bags to save; there never are any. */
IOReturn
AppleKeyStoreUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	releaseNotificationPort(port);
	return kIOReturnSuccess;
}

/*
 * kAKSWrapKey and kAKSUnwrapKey. A wrapped key is 8 bytes longer than the key, as with AES key
 * wrap (RFC 3394), which is what callers size their buffers for: a mark, the class, and the key
 * mixed with a fixed pattern. Not encryption: there is no secret here to encrypt with. So the
 * copies on the stack are as good as the key itself, and are cleared before the call returns.
 */
static const uint8_t kWrapMark[4] = { 'H', 'K', 'w', 'r' };

static void
wrapMix(uint8_t * bytes, size_t length)
{
	for (size_t i = 0; i < length; i++) {
		bytes[i] ^= (uint8_t)(0x5a + 37 * i);
	}
}

/* A structure answer; a big buffer on the other side arrives as a memory descriptor. */
IOReturn
AppleKeyStoreUserClient::answer(IOExternalMethodArguments * args, const uint8_t * bytes, size_t length)
{
	if (args->structureOutputDescriptor != NULL) {
		IOMemoryDescriptor * out = args->structureOutputDescriptor;
		IOReturn ret;

		if (out->getLength() < length) {
			return kIOReturnNoSpace;
		}
		ret = out->prepare();
		if (ret == kIOReturnSuccess) {
			out->writeBytes(0, bytes, length);
			out->complete();
			args->structureOutputDescriptorSize = (uint32_t) length;
		}
		return ret;
	}
	if (args->structureOutput == NULL || args->structureOutputSize < length) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, bytes, length);
	args->structureOutputSize = (uint32_t) length;
	return kIOReturnSuccess;
}

/* (an asynchronous call's wake port is the driver's once it succeeds, and none is kept: given back, not left behind) */
IOReturn
AppleKeyStoreUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	IOReturn result = method(selector, args);

	if (result != kIOReturnSuccess && (selector == kAKSChangeSecret || selector == kAKSVerifyPassword || selector == kAKSUnlockDevice)) {
		char name[32] = "?", line[160] = "";
		size_t at = 0;

		proc_selfname(name, sizeof(name));
		for (uint32_t i = 0; i < args->scalarInputCount && at < sizeof(line) - 20; i++) {
			at += snprintf(line + at, sizeof(line) - at, " %llx", args->scalarInput[i]);
		}
		IOLog("MiniAppleKeyStore: %s[%d] selector %#x refused (%#x): scalars%s; structure %u in, %u out\n", name, proc_selfpid(), selector,
		    result, line, args->structureInputSize, args->structureOutputSize);
	}

	(void) dispatch;
	(void) target;
	(void) reference;
	if (result == kIOReturnSuccess && args->asyncWakePort != MACH_PORT_NULL) {
		releaseAsyncReference64(args->asyncReference);
	}
	return result;
}

IOReturn
AppleKeyStoreUserClient::method(uint32_t selector, IOExternalMethodArguments * args)
{
	static const uint8_t bagUUID[16] = { 0x72, 0x65, 0x64, 0x77, 0x6f, 0x6f, 0x64, 0x00, 0x6b, 0x65, 0x79, 0x62, 0x61, 0x67, 0x00, 0x01 };
	uint8_t der[128];
	uint64_t * out = args->scalarOutput;

	switch (selector) {
	case kAKSLockDevice:
	case kAKSLockDeviceNow:
		passcodeLock();
		return kIOReturnSuccess;

	case kAKSUnlockDevice:
		return passcodeUnlock(args);

	case kAKSVerifyPassword: {
		uint8_t item[8 + 256 + 64];
		size_t length = args->structureInputSize;
		IOReturn ret = kIOReturnBadArgument;

		if (args->structureInputSize == 0 && args->scalarInputCount >= 4 && args->scalarInput[3] != 0 && args->scalarInput[3] <= sizeof(item)) {
			/* (or its address and length, among the numbers) */
			length = (size_t) args->scalarInput[3];
			if (copyin((user_addr_t) args->scalarInput[2], item, length) == 0) {
				ret = passcodeVerify(item, length);
				if (ret == kIOReturnBadArgument) {
					IOLog("MiniAppleKeyStore: verify: %lu bytes not understood, beginning %02x %02x %02x %02x\n", length,
					    item[0], item[1], item[2], item[3]);
				}
			}
			memset_s(item, sizeof(item), 0, sizeof(item));
		} else if (args->structureInput != NULL && length <= sizeof(item)) {
			memcpy(item, args->structureInput, length);
			ret = passcodeVerify(item, length);
			memset_s(item, sizeof(item), 0, sizeof(item));
		}
		return ret;
	}

	case kAKSChangeSecret: {
		IOReturn ret;
		char procname[32] = "?";

		proc_selfname(procname, sizeof(procname));
		if (strcmp(procname, "keybagd") != 0 || !proc_suser_self()) {
			return kIOReturnNotPrivileged;
		}
		ret = passcodeChange(args);
		if (ret == kIOReturnSuccess && args->scalarOutputCount >= 1) {
			out[0] = kAKSNewBag;
			args->scalarOutputCount = 1;
		}
		return ret;
	}

	case kAKSSaveBag: {
		/* (keybagd keeps this one, and nothing reads it: the state is kept by userland/init/codigo.c) */
		static const uint8_t bag[16] = "Darwin: no keys";

		return answer(args, bag, sizeof(bag));
	}

	/* A lock assertion keeps an unlocked phone unlocked and is not to be had once it is locked: by asking for one
	 * SpringBoard finds out whether the passcode is due. */
	case kAKSAssertHold:
		return passcodeLocked() ? kIOReturnNotPermitted : kIOReturnSuccess;

	case kAKSOpenCheck:
	case kAKSUnlockBag:
	case kAKSLockBag:
	case kAKSUnloadBag:
	case kAKSSetSystem:
	case kAKSChangeSecretEnd:
	case kAKSAssertDrop:
	case kAKSAssertPromote:
	case kAKSAssertConsume:
	case kAKSPrewarm:
		return kIOReturnSuccess;

	case kAKSGetLockState:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		{
			PasscodeView view;

			passcodeView(&view);
			out[0] = view.bits;
		}
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kAKSGetSystem:
	case kAKSGeneration:
		if (args->scalarOutputCount >= 1) {
			out[0] = 0;
			args->scalarOutputCount = 1;
		}
		return kIOReturnSuccess;

	case kAKSGetDeviceState:
	case kAKSGetExtendedState:
		return answer(args, der, deviceState(der));

	case kAKSGetConfiguration:
		return answer(args, der, configuration(der));

	case kAKSGetBagUUID:
		return answer(args, bagUUID, sizeof(bagUUID));

	case kAKSNotifyStateSet:
		gAKSNotifyState = true;
		return kIOReturnSuccess;

	case kAKSWrapKey: {
		uint8_t wrapped[8 + 64];
		size_t length = args->structureInputSize;
		IOReturn ret;

		if (args->structureInput == NULL || length == 0 || length > 64 || args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		/* (the class as the wrapped key keeps it: its low byte) */
		if ((uint8_t)args->scalarInput[1] == kAKSClassPasscodeOnly) {
			PasscodeView view;

			passcodeView(&view);
			if (view.lockState != 0) {
				return kIOReturnNotPermitted;
			}
		}
		memcpy(wrapped, kWrapMark, sizeof(kWrapMark));
		wrapped[4] = (uint8_t)args->scalarInput[1];
		wrapped[5] = wrapped[6] = wrapped[7] = 0;
		memcpy(wrapped + 8, args->structureInput, length);
		wrapMix(wrapped + 8, length);
		if (args->scalarOutputCount >= 1) {
			out[0] = args->scalarInput[1];
			args->scalarOutputCount = 1;
		}
		ret = answer(args, wrapped, 8 + length);
		memset_s(wrapped, sizeof(wrapped), 0, sizeof(wrapped));
		return ret;
	}

	case kAKSUnwrapKey: {
		uint8_t key[64];
		const uint8_t * wrapped = (const uint8_t *)args->structureInput;
		size_t length = args->structureInputSize;
		IOReturn ret;

		if (wrapped == NULL || length <= 8 || length > 8 + sizeof(key) || memcmp(wrapped, kWrapMark, sizeof(kWrapMark)) != 0) {
			return kIOReturnBadArgument;
		}
		/* a key wrapped for one class is not given out to a caller that asks for it under another */
		if (args->scalarInputCount >= 2 && wrapped[4] != (uint8_t)args->scalarInput[1]) {
			return kIOReturnNotPermitted;
		}
		memcpy(key, wrapped + 8, length - 8);
		wrapMix(key, length - 8);
		ret = answer(args, key, length - 8);
		memset_s(key, sizeof(key), 0, sizeof(key));
		return ret;
	}

	case kAKSNotifyStateIsSet:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = gAKSNotifyState;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	default:
		break;
	}

	if (selector < 256 && !(gAKSLogged[selector / 64] & (1ULL << (selector % 64)))) {
		char procname[32] = "?";

		gAKSLogged[selector / 64] |= 1ULL << (selector % 64);
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniAppleKeyStore: %s[%d] selector 0x%x not implemented (scalars %u in, %u out; structure %u in, %u out)\n",
		    procname, proc_selfpid(), selector, args->scalarInputCount, args->scalarOutputCount, args->structureInputSize,
		    args->structureOutputSize);
	}
	return kIOReturnUnsupported;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

void
MiniAppleKeyStoreStart(void)
{
	/* user space looks for it by class, and by the path IOService:/IOResources/AppleKeyStore */
	IOService * resources = IOService::getResourceService();
	AppleKeyStore * store = OSTypeAlloc(AppleKeyStore);

	if (resources == NULL || store == NULL || !store->init() || !store->attach(resources)) {
		OSSafeReleaseNULL(store);
		IOLog("MiniAppleKeyStore: cannot create the service\n");
		return;
	}
	if (!store->start(resources)) {
		store->detach(resources);
	}
	store->release();
}
