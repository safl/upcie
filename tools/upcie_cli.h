// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * The built-in commands of the upcie front-end, each in its own source file
 */
#ifndef UPCIE_CLI_H
#define UPCIE_CLI_H

/**
 * Runs 'upcie perf'
 *
 * @param argc The number of arguments after 'perf'
 * @param argv The arguments after 'perf'
 *
 * @return The exit status of the command
 */
int
upcie_perf(int argc, char **argv);

/**
 * Runs 'upcie conform'
 *
 * @param argc The number of arguments after 'conform'
 * @param argv The arguments after 'conform'
 *
 * @return The exit status of the command
 */
int
upcie_conform(int argc, char **argv);

/**
 * Runs 'upcie env'
 *
 * @param argc The number of arguments after 'env'
 * @param argv The arguments after 'env'
 *
 * @return The exit status of the command
 */
int
upcie_env(int argc, char **argv);

#endif
