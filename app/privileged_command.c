#include <Security/Authorization.h>
#include <Security/AuthorizationTags.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* This non-sandboxed installer uses the documented Authorization Services
 * execution path for a single, fixed set of driver-management operations. */
enum {
    kProxyAudioCommandSucceeded = 0,
    kProxyAudioAuthorizationCancelled = 1,
    kProxyAudioCommandFailed = 2,
    kProxyAudioAuthorizationFailed = 3,
    kProxyAudioExecutionFailed = 4,
    kProxyAudioResultMissing = 5,
};

static void set_message(char **output, const char *format, ...) {
    va_list args;
    va_start(args, format);
    vasprintf(output, format, args);
    va_end(args);
}

int proxy_audio_run_privileged(const char *command, const char *prompt, char **output) {
    if (output == NULL) {
        return kProxyAudioCommandFailed;
    }
    *output = NULL;

    AuthorizationRef authorization = NULL;
    OSStatus status = AuthorizationCreate(
        NULL, kAuthorizationEmptyEnvironment, kAuthorizationFlagDefaults, &authorization);
    if (status != errAuthorizationSuccess) {
        set_message(output, "Could not prepare administrator authorization (%d).", (int)status);
        return kProxyAudioAuthorizationFailed;
    }

    char toolPath[] = "/bin/sh";
    AuthorizationItem executeItem = {
        kAuthorizationRightExecute,
        (UInt32)strlen(toolPath),
        toolPath,
        0,
    };
    AuthorizationRights rights = {1, &executeItem};
    AuthorizationItem promptItem = {
        kAuthorizationEnvironmentPrompt,
        (UInt32)strlen(prompt),
        (void *)prompt,
        0,
    };
    AuthorizationEnvironment environment = {1, &promptItem};
    status = AuthorizationCopyRights(
        authorization,
        &rights,
        &environment,
        kAuthorizationFlagInteractionAllowed | kAuthorizationFlagExtendRights,
        NULL);
    if (status != errAuthorizationSuccess) {
        AuthorizationFree(authorization, kAuthorizationFlagDestroyRights);
        if (status == errAuthorizationCanceled) {
            return kProxyAudioAuthorizationCancelled;
        }
        set_message(output, "Administrator authorization failed (%d).", (int)status);
        return kProxyAudioAuthorizationFailed;
    }

    const char *marker = "__PROXY_AUDIO_EXIT_STATUS__=";
    const char *restartMarker = "__PROXY_AUDIO_RESTART_STATUS__=";
    char *wrappedCommand = NULL;
    if (asprintf(&wrappedCommand,
                 "%s 2>&1; result=$?; printf '\\n%s%%d\\n' \"$result\"; "
                 "if [ \"$result\" -eq 0 ]; then "
                 "/usr/bin/killall -9 coreaudiod >/dev/null 2>&1; "
                 "restart_result=$?; printf '\\n%s%%d\\n' \"$restart_result\"; "
                 "fi; exit \"$result\"",
                 command,
                 marker,
                 restartMarker) < 0) {
        AuthorizationFree(authorization, kAuthorizationFlagDestroyRights);
        set_message(output, "Could not prepare the privileged operation.");
        return kProxyAudioExecutionFailed;
    }

    char *arguments[] = {"-c", wrappedCommand, NULL};
    FILE *communicationsPipe = NULL;
    status = AuthorizationExecuteWithPrivileges(
        authorization,
        toolPath,
        kAuthorizationFlagDefaults,
        arguments,
        &communicationsPipe);
    free(wrappedCommand);
    if (status != errAuthorizationSuccess || communicationsPipe == NULL) {
        AuthorizationFree(authorization, kAuthorizationFlagDestroyRights);
        set_message(output, "Could not start the privileged operation (%d).", (int)status);
        return kProxyAudioExecutionFailed;
    }

    size_t capacity = 4096;
    size_t length = 0;
    char *result = malloc(capacity);
    if (result == NULL) {
        fclose(communicationsPipe);
        AuthorizationFree(authorization, kAuthorizationFlagDestroyRights);
        set_message(output, "Not enough memory to read the privileged operation result.");
        return kProxyAudioResultMissing;
    }

    char buffer[2048];
    size_t bytesRead = 0;
    while ((bytesRead = fread(buffer, 1, sizeof(buffer), communicationsPipe)) > 0) {
        if (length + bytesRead + 1 > capacity) {
            size_t newCapacity = capacity;
            while (newCapacity < length + bytesRead + 1) {
                newCapacity *= 2;
            }
            char *largerResult = realloc(result, newCapacity);
            if (largerResult == NULL) {
                free(result);
                fclose(communicationsPipe);
                AuthorizationFree(authorization, kAuthorizationFlagDestroyRights);
                set_message(output, "Not enough memory to read the privileged operation result.");
                return kProxyAudioResultMissing;
            }
            result = largerResult;
            capacity = newCapacity;
        }
        memcpy(result + length, buffer, bytesRead);
        length += bytesRead;
    }
    result[length] = '\0';
    fclose(communicationsPipe);
    AuthorizationFree(authorization, kAuthorizationFlagDestroyRights);

    char *statusMarker = strstr(result, marker);
    if (statusMarker == NULL) {
        set_message(output, "The privileged operation ended without returning a result.");
        free(result);
        return kProxyAudioResultMissing;
    }

    int commandStatus = atoi(statusMarker + strlen(marker));
    char *restartStatusMarker = strstr(statusMarker + strlen(marker), restartMarker);
    int restartStatus = restartStatusMarker == NULL
        ? -1
        : atoi(restartStatusMarker + strlen(restartMarker));
    if (statusMarker > result && statusMarker[-1] == '\n') {
        statusMarker[-1] = '\0';
    } else {
        *statusMarker = '\0';
    }

    if (commandStatus == 0 && restartStatusMarker == NULL) {
        free(result);
        set_message(output, "The driver operation completed, but CoreAudio did not return a restart result.");
        return kProxyAudioResultMissing;
    }
    if (commandStatus == 0 && restartStatus != 0) {
        free(result);
        set_message(output, "The driver files were updated, but CoreAudio could not be restarted. Try `sudo killall -9 coreaudiod`.");
        return kProxyAudioCommandFailed;
    }

    *output = result;
    return commandStatus == 0 ? kProxyAudioCommandSucceeded : kProxyAudioCommandFailed;
}
