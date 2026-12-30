/* The device passcode, kept by the kernel (PasscodeState.cpp) for MiniAppleKeyStore.cpp and the fingerprint reader. */
#ifndef PASSCODE_STATE_H
#define PASSCODE_STATE_H

#include <IOKit/IOReturn.h>
#include <IOKit/IOUserClient.h>

class IOService;

struct PasscodeView {
	uint32_t bits;          /* aks lock state: 1 locked, 2 no passcode, 4 unlocked since boot */
	uint32_t lockState;     /* MobileKeyBag's: 0 unlocked, 1 locked, 3 no passcode */
	uint32_t failed;
	uint64_t backoff;       /* seconds before another try is taken */
};

void     passcodeStart(IOService * service);    /* SERVICE: whose clients are told of every change */
void     passcodeView(PasscodeView * view);
IOReturn passcodeUnlock(IOExternalMethodArguments * args);
IOReturn passcodeVerify(const uint8_t * item, size_t length);   /* { u32 n; n x { u32 length; bytes } }, the first the passcode */
IOReturn passcodeChange(IOExternalMethodArguments * args);
void     passcodeLock(void);
bool     passcodeLocked(void);
/* MiniCredentialManager.cpp: the passcode typed in a context, and that it was found right */
bool     credentialPassphrase(const uint8_t name[16], uint8_t * out, size_t most, size_t * length);
void     credentialValidated(const uint8_t name[16]);
/* an enrolled finger (or face) was recognised: as a good passcode, if one was typed since boot. 0, or an errno */
extern "C" int darwin_passcode_biometric(const char * what);

#endif
