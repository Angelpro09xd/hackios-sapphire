/*
 * A stand-in for Apple's AppleCredentialManager: the contexts in which user space gathers proofs of who holds the phone (a passcode
 * typed, a finger recognised) and hands them on. ManagedConfiguration puts a new passcode in one, keybagd is given the context's
 * name -- 16 random bytes: whoever has them has the context -- and MiniAppleKeyStore.cpp takes the passcode out of it.
 *
 * One call: IOConnectCallStructMethod(0) with { "DRCS", command, 0, flags, 2 } and the command's bytes (ACMLib, linked into every
 * client: worked out from ManagedConfiguration of Darwin 27). Its errors are small negative numbers: -3 not understood (clients then
 * try an older command), -4 no memory, -7 no such credential.
 *
 * What says that a passcode or a finger was found right is made here alone, never taken from user space.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <sys/proc.h>
#include <sys/random.h>
#include <sys/systm.h>
#include <string.h>
#include <os/atomic_private.h>
extern "C" {
#include <corecrypto/cc.h>
#include <libkern/crypto/register_crypto.h>
extern crypto_functions_t g_crypto_funcs;
#include <corecrypto/cchkdf.h>
#include <corecrypto/ccmode.h>
#include <corecrypto/ccsha2.h>
}
#include "MiniDrivers.h"
#include "PasscodeState.h"

#define ACM_MAGIC       0x53435244u
#define ACM_BAD         ((IOReturn) -3)
#define ACM_NO_MEMORY   ((IOReturn) -4)
#define ACM_NONE        ((IOReturn) -7)

enum {
	kCreateOld = 0x01, kDelete = 0x02, kVerifyPolicy = 0x03, kContains = 0x04, kAdd = 0x05, kRemoveValue = 0x06, kRemoveType = 0x09,
	kContainsPurpose = 0x0d, kReplacePassphrase = 0x0f, kRemovePurpose = 0x10, kRestoreOld = 0x12, kExternalForm = 0x13, kGetEnvironment = 0x19,
	kCreate = 0x24, kRestore = 0x25, kSetData = 0x28, kGetData = 0x29, kSetEnvironment = 0x2c, kSEPControl = 0x33, kCreateFlags = 0x34, kCopyData = 0x35,
	kCredentialProperty = 0x36,
};

/* credentials: { type, scope..., 0x1c: the length of what follows 0x20 } */
enum { kPasscodeValidated = 1, kPassphrase = 2, kBiometryMatched = 3, kPasscodeValidated2 = 10, kPassphraseExtractable = 13, kLastCredential = 23 };
enum { kRequirementKofN = 7, BIOMETRY_REQUIREMENT = 0xdd };
#define CREDENTIAL_HEAD 0x20u
#define kDataPassphrase 7u              /* the data ManagedConfiguration puts a new passcode in, bare */
#define kDataSeed       13u
#define CREDENTIAL_MAX  0x200u
#define VARIABLES       64u
#define VARIABLE_MAX    0x80u
#define kVariablePools   0x45u          /* the environment's variable that tells how many contexts there can be */
#define CONTEXTS_KEPT   64u             /* of CONTEXTS, those for contexts their owner does not want to lose */
#define DATA_MAX        0xe00u
#define CREDENTIALS     12u
#define DATAS           8u
#define CONTEXTS        512u

struct Item {
	Item *   next;
	uint32_t type, length;
	uint8_t  bytes[];
};
struct Context {
	Context * next;
	void *    owner;                /* the client that made it: gone with it */
	uint8_t   name[16];
	uint32_t  number;
	Item *    credentials, * data;
};

static IOLock *   gACMLock;
static Context *  gContexts;
static uint32_t   gContextCount, gContextNumber;
static Item *     gVariables;           /* the environment's variables that were set, until the next boot */
static uint64_t   gACMLogged;

static uint32_t
word(const uint8_t * p)
{
	uint32_t w;

	memcpy(&w, p, sizeof(w));
	return w;
}

static void
itemFree(Item * item)
{
	const size_t size = sizeof(Item) + item->length;

	cc_clear(size, item);
	IOFreeData(item, size);
}

static Item *
itemMake(uint32_t type, const uint8_t * bytes, uint32_t length)
{
	Item * item = (Item *) IOMallocData(sizeof(Item) + length);

	if (item != NULL) {
		item->next = NULL;
		item->type = type;
		item->length = length;
		memcpy(item->bytes, bytes, length);
	}
	return item;
}

/* those of a list that DROP says, freed (gACMLock held) */
template <typename F> static bool
itemsDrop(Item ** at, F drop)
{
	bool any = false;

	while (*at != NULL) {
		Item * item = *at;

		if (drop(item)) {
			*at = item->next;
			itemFree(item);
			any = true;
		} else {
			at = &item->next;
		}
	}
	return any;
}

static bool
itemPut(Item ** list, Item * item, unsigned most)
{
	unsigned n = 0;

	for (; *list != NULL; list = &(*list)->next) {
		n++;
	}
	if (n >= most) {
		itemFree(item);
		return false;
	}
	*list = item;
	return true;
}

static Item *
itemFind(Item * item, uint32_t type)
{
	while (item != NULL && item->type != type) {
		item = item->next;
	}
	return item;
}

static Context *
contextFind(const uint8_t name[16])
{
	Context * c = gContexts;

	while (c != NULL && cc_cmp_safe(16, c->name, name) != 0) {
		c = c->next;
	}
	return c;
}

template <typename F> static void
contextsDrop(F drop)
{
	for (Context ** at = &gContexts; *at != NULL;) {
		Context * c = *at;

		if (drop(c)) {
			*at = c->next;
			itemsDrop(&c->credentials, [](Item *) { return true; });
			itemsDrop(&c->data, [](Item *) { return true; });
			cc_clear(sizeof(c->name), c->name);
			IOFreeType(c, Context);
			gContextCount--;
		} else {
			at = &c->next;
		}
	}
}

/* a passphrase credential: { head, purpose, length, 128 bytes } */
static bool
passphraseOf(const Item * item, const uint8_t ** bytes, uint32_t * length)
{
	if (item == NULL || item->length < CREDENTIAL_HEAD + 8 || word(item->bytes + 0x24) > item->length - CREDENTIAL_HEAD - 8) {
		return false;
	}
	*length = word(item->bytes + 0x24);
	*bytes = item->bytes + 0x28;
	return true;
}

/*
 * How a secret travels between LocalAuthentication and a context (ACMEncryptDataEx, version 2): { 2, an IV of 16 bytes, the text,
 * its tag of 16 } by AES-256-GCM, the key HKDF-SHA256 of the context's seed salted with its name. In the context it is kept bare:
 * who does not ask for this encoding (ManagedConfiguration) gets it so.
 */
#define SEALED_EXTRA 33u

static bool
sealing(const Context * c, bool open, const uint8_t * iv, const uint8_t * in, size_t n, uint8_t * out, uint8_t tag[16])
{
	static const char what[] = "acm_transport";
	const Item * seed = itemFind(c->data, kDataSeed);
	const struct ccmode_gcm * mode = open ? g_crypto_funcs->ccaes_gcm_decrypt : g_crypto_funcs->ccaes_gcm_encrypt;
	uint8_t key[32];
	bool good = false;

	if (seed == NULL || mode == NULL ||
	    cchkdf(ccsha256_di(), seed->length, seed->bytes, sizeof(c->name), c->name, sizeof(what) - 1, what, sizeof(key), key) != 0) {
		return false;
	}
	if (ccgcm_ctx * ctx = (ccgcm_ctx *) IOMallocData(ccgcm_context_size(mode))) {
		good = ccgcm_init(mode, ctx, sizeof(key), key) == 0 && ccgcm_set_iv(mode, ctx, 16, iv) == 0 &&
		    ccgcm_update(mode, ctx, n, in, out) == 0 && ccgcm_finalize(mode, ctx, 16, tag) == 0;
		cc_clear(ccgcm_context_size(mode), ctx);
		IOFreeData(ctx, ccgcm_context_size(mode));
	}
	cc_clear(sizeof(key), key);
	return good;
}

static Item *
itemUnsealed(const Context * c, uint32_t type, const uint8_t * bytes, uint32_t length)
{
	const uint32_t n = length > SEALED_EXTRA ? length - SEALED_EXTRA : 0;
	uint8_t tag[16];
	Item * item;

	if (n == 0 || bytes[0] != 2 || (item = itemMake(type, bytes + 17, n)) == NULL) {
		return NULL;
	}
	memcpy(tag, bytes + 17 + n, sizeof(tag));
	if (!sealing(c, true, bytes + 1, bytes + 17, n, item->bytes, tag) || cc_cmp_safe(sizeof(tag), tag, bytes + 17 + n) != 0) {
		itemFree(item);
		return NULL;
	}
	return item;
}

/* the parameters after a request, { count, { type, length, value }... }: is the one of the encoding there, and is it 2? */
static bool
sealedAsked(const uint8_t * in, uint32_t length)
{
	uint32_t at = 4;

	for (uint32_t n = length >= 4 ? word(in) : 0; n != 0 && at + 8 <= length; n--) {
		const uint32_t type = word(in + at), size = word(in + at + 4);

		at += 8;
		if (size > length - at) {
			break;
		}
		if (type == 14 && size >= 1) {
			return in[at] == 2;
		}
		at += size;
	}
	return false;
}

/* The passcode typed that the context NAME holds, into OUT (MOST bytes): for the key store alone;
 * none in it: a length of 0. False: no such context. */
bool
credentialPassphrase(const uint8_t name[16], uint8_t * out, size_t most, size_t * length)
{
	const uint8_t * bytes;
	uint32_t n = 0;
	bool found = false;

	IOLockLock(gACMLock);
	*length = 0;
	if (Context * c = contextFind(name)) {
		found = true;
		const Item * plain = itemFind(c->data, kDataPassphrase);

		if (passphraseOf(itemFind(c->credentials, kPassphrase), &bytes, &n) && n <= most) {
			memcpy(out, bytes, n);
			*length = n;
		} else if (plain != NULL && plain->length <= most) {
			memcpy(out, plain->bytes, plain->length);
			*length = plain->length;
		}
	}
	IOLockUnlock(gACMLock);
	return found;
}

/* A credential of TYPE that only the kernel can say, put in the context NAME. False: there is no such context */
static bool
credentialSay(const uint8_t name[16], uint32_t type)
{
	uint8_t bytes[CREDENTIAL_HEAD + 0x1c] = {};
	const uint32_t one = 1, size = 0x1c;
	bool said = false;

	memcpy(bytes, &type, 4);
	memcpy(bytes + 4, &one, 4);
	memcpy(bytes + 0x1c, &size, 4);
	IOLockLock(gACMLock);
	if (Context * c = contextFind(name)) {
		said = true;
		if (itemFind(c->credentials, type) == NULL) {
			if (Item * item = itemMake(type, bytes, sizeof(bytes))) {
				itemPut(&c->credentials, item, CREDENTIALS);
			}
		}
	}
	IOLockUnlock(gACMLock);
	return said;
}

/* The passcode was found right for the context NAME: said in it, for the policies that want one */
void
credentialValidated(const uint8_t name[16])
{
	(void) credentialSay(name, kPasscodeValidated);
}

/* An enrolled finger was matched for the context NAME (bsd/dev/board/qsee_ctl.c, which asks the sensor's driver first) */
extern "C" int
darwin_credential_biometric(const uint8_t name[16])
{
	const bool said = credentialSay(name, kBiometryMatched);

	IOLog("MiniCredentialManager: a finger matched for pid %d's request: %s\n", proc_selfpid(), said ? "said in its context" : "no such context");
	return said ? 0 : ENOENT;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class AppleCredentialManager : public IOService
{
	OSDeclareDefaultStructors(AppleCredentialManager);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleCredentialManager, IOService);

bool
AppleCredentialManager::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "AppleCredentialManagerUserClient");
	setName("AppleCredentialManager");
	registerService();
	return true;
}

class AppleCredentialManagerUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleCredentialManagerUserClient);

public:
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
private:
	IOReturn command(uint8_t what, const uint8_t * in, uint32_t length, uint8_t * out, uint32_t * outLength);
	IOReturn create(uint8_t * out, uint32_t * outLength, bool numbered);
};

OSDefineMetaClassAndStructors(AppleCredentialManagerUserClient, IOUserClient);

IOReturn
AppleCredentialManagerUserClient::clientClose(void)
{
	IOLockLock(gACMLock);
	contextsDrop([this](Context * c) { return c->owner == this; });
	IOLockUnlock(gACMLock);
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

#define QUIET   70      /* the level from which the clients' library writes its log */

IOReturn
AppleCredentialManagerUserClient::create(uint8_t * out, uint32_t * outLength, bool numbered)
{
	const uint32_t size = numbered ? 21 : 17;
	Context * c;

	if (out == NULL || *outLength < size) {
		return ACM_BAD;
	}
	c = IOMallocType(Context);
	c->owner = this;
	read_random(c->name, sizeof(c->name));
	IOLockLock(gACMLock);
	if (gContextCount >= CONTEXTS) {
		IOLockUnlock(gACMLock);
		IOFreeType(c, Context);
		return ACM_NO_MEMORY;
	}
	gContextCount++;
	c->number = ++gContextNumber;
	c->next = gContexts;
	gContexts = c;
	memcpy(out, c->name, 16);
	out[16] = QUIET;
	if (numbered) {
		memcpy(out + 17, &c->number, 4);
	}
	IOLockUnlock(gACMLock);
	*outLength = size;
	return kIOReturnSuccess;
}

/* the credentials user space may put in: not those that say something was found right */
static bool
credentialTaken(const uint8_t * bytes, uint32_t length)
{
	const uint32_t type = length >= CREDENTIAL_HEAD ? word(bytes) : 0;

	return length >= CREDENTIAL_HEAD && length <= CREDENTIAL_MAX && word(bytes + 0x1c) == length - CREDENTIAL_HEAD && type != 0 &&
	       type <= kLastCredential && type != kPasscodeValidated && type != kPasscodeValidated2 && type != kBiometryMatched;
}

IOReturn
AppleCredentialManagerUserClient::command(uint8_t what, const uint8_t * in, uint32_t length, uint8_t * out, uint32_t * outLength)
{
	const uint32_t room = out != NULL ? *outLength : 0;
	IOReturn result = ACM_BAD;
	Context * c;
	uint32_t answer = 0;

	*outLength = 0;
	switch (what) {
	case kCreateOld:
	case kCreate:
	case kCreateFlags:
		*outLength = room;
		result = create(out, outLength, what != kCreateOld);
		if (result != kIOReturnSuccess) {
			*outLength = 0;
		}
		return result;
	case kSetEnvironment:
		/* { type, 2, length, two contexts' names, the value }: without a value, none any more */
		if (length < 0x2c || word(in + 8) > VARIABLE_MAX || word(in + 8) > length - 0x2c) {
			return ACM_BAD;
		}
		result = kIOReturnSuccess;
		IOLockLock(gACMLock);
		answer = word(in);
		itemsDrop(&gVariables, [answer](Item * i) { return i->type == answer; });
		if (word(in + 8) != 0) {
			Item * item = itemMake(answer, in + 0x2c, word(in + 8));

			result = item != NULL && itemPut(&gVariables, item, VARIABLES) ? kIOReturnSuccess : ACM_NO_MEMORY;
		}
		IOLockUnlock(gACMLock);
		return result;
	case kGetEnvironment:
		/*
		 * coreauthd takes the contexts of others back when there are more than this says there is room for: without an
		 * answer that is any other at all, and Settings, which holds two, never got past its own passcode sheet
		 */
		if (length >= 4 && word(in) == kVariablePools && room >= 26) {
			uint16_t pools[13] = {};

			IOLockLock(gACMLock);
			pools[0] = CONTEXTS;
			pools[1] = CONTEXTS_KEPT;
			pools[3] = (uint16_t) gContextCount;
			IOLockUnlock(gACMLock);
			memcpy(out, pools, sizeof(pools));
			*outLength = sizeof(pools);
			return kIOReturnSuccess;
		}
		if (length >= 4) {
			IOLockLock(gACMLock);
			if (const Item * item = itemFind(gVariables, word(in))) {
				if (room >= item->length) {
					memcpy(out, item->bytes, item->length);
					*outLength = item->length;
					result = kIOReturnSuccess;
				}
			} else {
				result = ACM_NONE;
			}
			IOLockUnlock(gACMLock);
		}
		return result;
	case kSEPControl:
		/*
		 * { a context's name or zeros, parameters: none, length 12, { 1, 2, 0 } }: Stolen Device Protection's timers and how
		 * they stand, { length, 0x100 of settings, 0x100 of state }. None runs here: state 0 and a grace period without end.
		 * Settings asks before it turns a passcode off or changes it, and does neither without an answer
		 */
		if (length >= 36 && word(in + 16) == 0 && word(in + 20) == 12 && word(in + 24) == 1 && word(in + 28) == 2 && room >= 4 + 0x200) {
			const uint32_t size = 0x200;

			bzero(out, 4 + size);
			memcpy(out, &size, sizeof(size));
			out[4 + 0x100 + 0x4a] = 3;
			*outLength = 4 + size;
			return kIOReturnSuccess;
		}
		return ACM_BAD;
	case kDelete: case kVerifyPolicy: case kContains: case kAdd: case kRemoveValue: case kRemoveType: case kContainsPurpose:
	case kReplacePassphrase: case kRemovePurpose: case kRestoreOld: case kExternalForm: case kRestore: case kSetData: case kGetData:
	case kCredentialProperty:
		if (length < 16) {
			return ACM_BAD;
		}
		break;
	case kCopyData:
		if (length < 0x2c) {
			return ACM_BAD;
		}
		break;
	default:
		return ACM_BAD;
	}

	IOLockLock(gACMLock);
	c = contextFind(what == kCopyData ? in + 4 : in);
	switch (what) {
	case kDelete:
		contextsDrop([c](Context * d) { return d == c; });
		result = kIOReturnSuccess;
		break;

	case kRestoreOld:
	case kRestore: {
		const uint32_t size = what == kRestore ? 9 : 5, known = c != NULL, number = c != NULL ? c->number : 0;

		if (room >= size) {
			memcpy(out, &known, 4);
			out[4] = QUIET;
			if (size == 9) {
				memcpy(out + 5, &number, 4);
			}
			*outLength = size;
			result = kIOReturnSuccess;
		}
		break;
	}

	case kExternalForm:
		result = c != NULL ? kIOReturnSuccess : ACM_BAD;
		break;

	case kContains:
	case kContainsPurpose:
		if (length < 0x18 || room < 4) {
			break;
		}
		if (c != NULL && what == kContains) {
			answer = itemFind(c->credentials, word(in + 16)) != NULL;
		} else if (c != NULL) {
			const Item * item = itemFind(c->credentials, kPassphrase);

			answer = item != NULL && item->length >= CREDENTIAL_HEAD + 4 && word(item->bytes + 0x20) == word(in + 16);
		}
		memcpy(out, &answer, 4);
		*outLength = 4;
		result = kIOReturnSuccess;
		break;

	case kReplacePassphrase:
	case kAdd: {
		Item * item;

		if (c == NULL || length < 0x14 + CREDENTIAL_HEAD || !credentialTaken(in + 16, length - 0x14)) {
			break;
		}
		item = itemMake(word(in + 16), in + 16, length - 0x14);
		if (item == NULL) {
			result = ACM_NO_MEMORY;
			break;
		}
		if (what == kReplacePassphrase || item->type == kPassphrase) {
			itemsDrop(&c->credentials, [](Item * i) { return i->type == kPassphrase; });
		}
		result = itemPut(&c->credentials, item, CREDENTIALS) ? kIOReturnSuccess : ACM_NO_MEMORY;
		break;
	}

	case kRemoveType:
	case kRemovePurpose:
		if (c != NULL && length >= 0x18) {
			const uint32_t which = word(in + 16);
			const bool purpose = what == kRemovePurpose;

			itemsDrop(&c->credentials, [which, purpose](Item * i) {
				return purpose ? i->type == kPassphrase && i->length >= CREDENTIAL_HEAD + 4 && word(i->bytes + 0x20) == which :
				       i->type == which;
			});
			result = kIOReturnSuccess;
		}
		break;

	case kRemoveValue:
		if (c != NULL && length > 0x14) {
			result = itemsDrop(&c->credentials, [in, length](Item * i) {
				return i->length == length - 0x14 && i->length > CREDENTIAL_HEAD && i->type == word(in + 16) &&
				       cc_cmp_safe(i->length - CREDENTIAL_HEAD, i->bytes + CREDENTIAL_HEAD, in + 16 + CREDENTIAL_HEAD) == 0;
			}) ? kIOReturnSuccess : ACM_NONE;
		}
		break;

	case kSetData:
		if (c != NULL && length >= 0x18 && word(in + 20) <= DATA_MAX && word(in + 20) <= length - 0x18) {
			const uint32_t type = word(in + 16), size = word(in + 20);

			itemsDrop(&c->data, [type](Item * i) { return i->type == type; });
			result = kIOReturnSuccess;
			if (size != 0) {
				Item * item = sealedAsked(in + 0x18 + size, length - 0x18 - size) ? itemUnsealed(c, type, in + 0x18, size) :
				    itemMake(type, in + 0x18, size);

				result = item != NULL && itemPut(&c->data, item, DATAS) ? kIOReturnSuccess : ACM_NO_MEMORY;
			}
		}
		break;

	case kGetData:
		/* (its other form asks for a property of the data: its length is the one there is to tell) */
		if (c != NULL && length >= 0x15) {
			const uint32_t type = word(in + 16);
			const Item * item = itemFind(c->data, type);
			const bool sealed = length >= 25 && sealedAsked(in + 21, length - 21);

			/* the seed with which a context's secrets are enciphered on their way: made when first asked for */
			if (item == NULL && type == kDataSeed) {
				uint8_t seed[32];

				read_random(seed, sizeof(seed));
				if (Item * made = itemMake(kDataSeed, seed, sizeof(seed))) {
					item = itemPut(&c->data, made, DATAS) ? made : NULL;
				}
			}
			if (item == NULL) {
				result = ACM_NONE;
			} else if (in[20] != 0 && room == 4) {
				const uint32_t size = item->length + (sealed ? SEALED_EXTRA : 0);

				memcpy(out, &size, 4);
				*outLength = 4;
				result = kIOReturnSuccess;
			} else if (sealed) {
				if (in[20] == 0 && room >= item->length + SEALED_EXTRA) {
					out[0] = 2;
					read_random(out + 1, 16);
					if (sealing(c, false, out + 1, item->bytes, item->length, out + 17, out + 17 + item->length)) {
						*outLength = item->length + SEALED_EXTRA;
						result = kIOReturnSuccess;
					}
				}
			} else if (in[20] == 0 && room >= item->length) {
				memcpy(out, item->bytes, item->length);
				*outLength = item->length;
				result = kIOReturnSuccess;
			}
		}
		break;

	case kCopyData:
		if (Context * to = contextFind(in + 20)) {
			const Item * item = c != NULL ? itemFind(c->data, word(in + 36)) : NULL;
			const uint32_t type = word(in + 40);
			Item * copy = item != NULL ? itemMake(type, item->bytes, item->length) : NULL;

			result = ACM_NONE;
			if (copy != NULL) {
				itemsDrop(&to->data, [type](Item * i) { return i->type == type; });
				result = itemPut(&to->data, copy, DATAS) ? kIOReturnSuccess : ACM_NO_MEMORY;
			}
		}
		break;

	case kCredentialProperty: {
		/* a passphrase meant to be taken out again (0x2bd), and what kind of passphrase one is (0xc9); never a passcode typed */
		const uint32_t type = length >= 0x18 ? word(in + 16) : 0, property = length >= 0x18 ? word(in + 20) : 0;
		const Item * item = c != NULL ? itemFind(c->credentials, type) : NULL;

		result = ACM_NONE;
		if (item != NULL && type == kPassphraseExtractable && property == 0x2bd && item->length >= CREDENTIAL_HEAD + 4) {
			const uint32_t size = word(item->bytes + 0x20);

			if (size <= item->length - CREDENTIAL_HEAD - 4 && size <= room) {
				memcpy(out, item->bytes + 0x24, size);
				*outLength = size;
				result = kIOReturnSuccess;
			}
		} else if (item != NULL && type == kPassphrase && property == 0xc9 && room >= 4) {
			memcpy(out, item->bytes + 0x20, 4);
			*outLength = 4;
			result = kIOReturnSuccess;
		}
		break;
	}

	case kVerifyPolicy: {
		/* { satisfied, a requirement { type, state, priority, length, ... } }: what is asked for is always the passcode found right */
		const size_t name = strnlen((const char *) in + 16, length - 16);
		char policy[64] = "";

		if (c == NULL || name >= length - 16 || room < 6 * sizeof(uint32_t)) {
			break;
		}
		strlcpy(policy, (const char *) in + 16, sizeof(policy));
		/* a finger does for any policy but one that is about the passcode; the passcode does for all but one that names biometry alone */
		const bool wantsFinger = strnstr(policy, "Biometr", sizeof(policy)) != NULL;
		const bool fingerDoes = wantsFinger || strnstr(policy, "Passcode", sizeof(policy)) == NULL;
		const bool good = (fingerDoes && itemFind(c->credentials, kBiometryMatched) != NULL) ||
		    itemFind(c->credentials, kPasscodeValidated) != NULL;
		/*
		 * The requirement: { type, state (1 wanted, 2 there), priority, length } and as many bytes as ACMLib has for the type (a
		 * passcode found right 4, a finger 221). A policy that takes either says so: { ..., K, N } and the N, of which K do --
		 * told only of the passcode, coreauthd would not offer the finger. ("Or", type 4, is there too, but it does not take it here.)
		 */
		const uint32_t satisfied = good, state = good ? 2 : 1;
		const bool either = !wantsFinger && fingerDoes;
		const size_t whole = 4 + (either ? 24 : 0) + (fingerDoes ? 16 + BIOMETRY_REQUIREMENT : 0) + (wantsFinger ? 0 : 20);
		uint8_t * at = out + 4;

		if (room < whole) {
			break;
		}
		bzero(out, whole);
		memcpy(out, &satisfied, 4);
		if (either) {
			const uint32_t oneOfTwo[6] = { kRequirementKofN, state, 0, 8, 1, 2 };
			memcpy(at, oneOfTwo, sizeof(oneOfTwo));
			at += sizeof(oneOfTwo);
		}
		if (fingerDoes) {
			const uint32_t finger[4] = { kBiometryMatched, state, 0, BIOMETRY_REQUIREMENT };
			memcpy(at, finger, sizeof(finger));
			at += sizeof(finger) + BIOMETRY_REQUIREMENT;
		}
		if (!wantsFinger) {
			const uint32_t passcode[4] = { kPasscodeValidated, state, 0, 4 };
			memcpy(at, passcode, sizeof(passcode));
		}
		*outLength = whole;
		IOLockUnlock(gACMLock);
		IOLog("MiniCredentialManager: policy %s asked for by pid %d: %s\n", policy, proc_selfpid(), good ? "satisfied" : "not satisfied");
		return kIOReturnSuccess;
	}
	default:
		break;
	}
	IOLockUnlock(gACMLock);
	return result;
}

IOReturn
AppleCredentialManagerUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	const uint8_t * in = (const uint8_t *) args->structureInput;
	const uint32_t length = args->structureInputSize;
	const uint32_t room = args->structureOutput != NULL ? args->structureOutputSize : 0;
	uint32_t outLength = room;
	IOReturn result = ACM_BAD;
	uint8_t what = 0;

	(void) dispatch;
	(void) target;
	(void) reference;
	if (selector == 0 && in != NULL && length >= 8 && word(in) == ACM_MAGIC) {
		what = in[4];
		result = command(what, in + 8, length - 8, (uint8_t *) args->structureOutput, &outLength);
		args->structureOutputSize = outLength;
	}
	if (result != kIOReturnSuccess && what < 64 && !(os_atomic_or_orig(&gACMLogged, 1ull << what, relaxed) & (1ull << what))) {
		char name[32] = "?";

		proc_selfname(name, sizeof(name));
		IOLog("MiniCredentialManager: %s[%d] command %#x (%u bytes in, room for %u%s): %d\n", name, proc_selfpid(), what, length,
		    room, args->structureOutputDescriptor != NULL ? ", out of line" : "", (int) result);
	}
	return result;
}

void
MiniCredentialManagerStart(void)
{
	IOService * resources = IOService::getResourceService();
	AppleCredentialManager * manager = OSTypeAlloc(AppleCredentialManager);

	gACMLock = IOLockAlloc();
	if (gACMLock == NULL || resources == NULL || manager == NULL || !manager->init() || !manager->attach(resources)) {
		OSSafeReleaseNULL(manager);
		IOLog("MiniCredentialManager: cannot create the service\n");
		return;
	}
	if (!manager->start(resources)) {
		manager->detach(resources);
	}
	manager->release();
}
