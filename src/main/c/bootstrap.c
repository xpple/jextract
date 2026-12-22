#define _POSIX_C_SOURCE 200809L
#include <dlfcn.h>
#include <jni.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#define LIB_SUFFIX ".dylib"
#else
#define LIB_SUFFIX ".so"
#endif

typedef void *(*CreateClangIndex)(int, int);
typedef void (*DisposeClangIndex)(void *);
typedef void (*EnableClangStackTraces)(void);
typedef jint (JNICALL *CreateJavaVM)(JavaVM **, void **, void *);

struct launch {
    char **argv;
    int argc;
    int status;
};

static void *load_library(const char *runtime, const char *relative, int flags)
{
    char path[PATH_MAX];
    int length = snprintf(path, sizeof(path), "%s/%s", runtime, relative);
    if (length < 0 || (size_t)length >= sizeof(path)) {
        fprintf(stderr, "Library path is too long: %s/%s\n", runtime, relative);
        exit(EXIT_FAILURE);
    }

    void *library = dlopen(path, RTLD_NOW | flags);
    if (library == NULL) {
        fprintf(stderr, "%s\n", dlerror());
        exit(EXIT_FAILURE);
    }
    return library;
}

static void *load_symbol(void *library, const char *name)
{
    void *symbol = dlsym(library, name);
    if (symbol == NULL) {
        fprintf(stderr, "Cannot resolve %s\n", name);
        exit(EXIT_FAILURE);
    }
    return symbol;
}

static int run_jextract(JNIEnv *env, int argc, char **argv)
{
    jclass tool = (*env)->FindClass(env, "org/openjdk/jextract/JextractTool");
    if (tool == NULL) return EXIT_FAILURE;
    jmethodID main_method = (*env)->GetStaticMethodID(env, tool, "runFromBootstrap", "([Ljava/lang/String;)V");
    if (main_method == NULL) return EXIT_FAILURE;

    jclass string = (*env)->FindClass(env, "java/lang/String");
    if (string == NULL) return EXIT_FAILURE;
    jmethodID from_bytes = (*env)->GetMethodID(env, string, "<init>", "([B)V");
    if (from_bytes == NULL) return EXIT_FAILURE;
    jobjectArray arguments = (*env)->NewObjectArray(env, argc, string, NULL);
    if (arguments == NULL) return EXIT_FAILURE;

    for (int i = 0; i < argc; i++) {
        jsize length = (jsize)strlen(argv[i]);
        jbyteArray bytes = (*env)->NewByteArray(env, length);
        if (bytes == NULL) return EXIT_FAILURE;
        (*env)->SetByteArrayRegion(env, bytes, 0, length, (const jbyte *)argv[i]);
        jstring argument = (*env)->NewObject(env, string, from_bytes, bytes);
        (*env)->DeleteLocalRef(env, bytes);
        if (argument == NULL) return EXIT_FAILURE;
        (*env)->SetObjectArrayElement(env, arguments, i, argument);
        (*env)->DeleteLocalRef(env, argument);
    }

    // runFromBootstrap exits with the status
    (*env)->CallStaticVoidMethod(env, tool, main_method, arguments);
    return (*env)->ExceptionCheck(env) ? EXIT_FAILURE : EXIT_SUCCESS;
}

static void *launch(void *data)
{
    struct launch *command = data;
    const char *runtime = command->argv[1];
    void *clang = load_library(runtime, "lib/libclang" LIB_SUFFIX, RTLD_LOCAL);
    CreateClangIndex create_index = (CreateClangIndex)load_symbol(clang, "clang_createIndex");
    DisposeClangIndex dispose_index = (DisposeClangIndex)load_symbol(clang, "clang_disposeIndex");
    EnableClangStackTraces enable_stack_traces = (EnableClangStackTraces)load_symbol(clang, "clang_enableStackTraces");

    void *index = create_index(0, 0);
    if (index == NULL) {
        fprintf(stderr, "clang_createIndex failed\n");
        return NULL;
    }
    dispose_index(index);
    // install LLVM's stack-trace handlers
    enable_stack_traces();

    void *jvm_library = load_library(runtime, "lib/server/libjvm" LIB_SUFFIX, RTLD_GLOBAL);
    CreateJavaVM create_vm = (CreateJavaVM)load_symbol(jvm_library, "JNI_CreateJavaVM");
    int first_arg = 2;
    while (first_arg < command->argc && strncmp(command->argv[first_arg], "-D", 2) == 0) {
        first_arg++;
    }
    JavaVMOption *options = calloc((size_t)first_arg, sizeof(*options));
    if (options == NULL) {
        perror("calloc");
        return NULL;
    }
    options[0].optionString = "--add-modules=org.openjdk.jextract";
    options[1].optionString = "--enable-native-access=org.openjdk.jextract";
    for (int i = 2; i < first_arg; i++) {
        options[i].optionString = command->argv[i];
    }
    JavaVMInitArgs vm_args = {
        .version = JNI_VERSION_1_8,
        .nOptions = first_arg,
        .options = options,
        .ignoreUnrecognized = JNI_FALSE,
    };
    if (first_arg < command->argc && strcmp(command->argv[first_arg], "--") == 0) {
        first_arg++;
    }

    JavaVM *vm;
    void *jni;
    jint result = create_vm(&vm, &jni, &vm_args);
    free(options);
    if (result != JNI_OK) {
        fprintf(stderr, "JNI_CreateJavaVM failed: %d\n", result);
        return NULL;
    }

    JNIEnv *env = jni;
    command->status = run_jextract(env, command->argc - first_arg, command->argv + first_arg);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionDescribe(env);
    if ((*vm)->DestroyJavaVM(vm) != JNI_OK) command->status = EXIT_FAILURE;
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <jextract-runtime> [-Dname=value ...] [--] [jextract arguments...]\n", argv[0]);
        return EXIT_FAILURE;
    }

    // run Java code on a dedicated thread
    struct launch command = { argv, argc, EXIT_FAILURE };
    pthread_t thread;
    int error = pthread_create(&thread, NULL, launch, &command);
    if (error == 0) error = pthread_join(thread, NULL);
    if (error != 0) {
        fprintf(stderr, "Launcher thread: %s\n", strerror(error));
        return EXIT_FAILURE;
    }
    return command.status;
}
