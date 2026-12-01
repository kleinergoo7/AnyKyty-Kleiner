# libc

## change [Run recipe]

- [Run recipe](../../../core/libs/prx/libc/src/RunReport.cpp) (libc) - `anyps5-recipe.json` records argv and ANYPS5 variables as the process received them. Windows process-environment capture has been checked with mixed-case names, secret filtering and a UTF-8 value, but no title has been run through the recipe. macOS (`_NSGetEnviron`, argv) capture has not been run. The config file name list covers only `ANYPS5_INPUT_CONFIG`; other configuration inputs are not recorded.
