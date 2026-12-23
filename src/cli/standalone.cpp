// SPDX-License-Identifier: Apache-2.0
// Build-tree tools use the same command functions as the installed ooa.
int OOA_COMMAND(int argc, char** argv);

int main(int argc, char** argv) {
    return OOA_COMMAND(argc, argv);
}
