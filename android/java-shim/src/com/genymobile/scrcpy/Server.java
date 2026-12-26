// SPDX-License-Identifier: Apache-2.0
package com.genymobile.scrcpy;

import java.io.File;

/**
 * Drop-in entry point allowing unmodified upstream {@code scrcpy v5.2} to boot
 * the hybrid native Blood {@code hydraulics-server.jar} via {@code SCRCPY_SERVER_PATH}.
 */
public final class Server {

    public static final String SERVER_PATH;

    static {
        String classPath = System.getProperty("java.class.path");
        if (classPath == null || classPath.isEmpty()) {
            SERVER_PATH = "";
        } else {
            SERVER_PATH = classPath.split(File.pathSeparator)[0];
        }
    }

    private Server() {
    }

    public static void main(String... args) {
        com.hydraulics.server.Server.main(args);
    }
}
