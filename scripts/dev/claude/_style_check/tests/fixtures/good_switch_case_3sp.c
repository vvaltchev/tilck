/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * Compliant under `--indent 3`: case labels are indented one full
 * level (+3 columns) from `switch`. The same file is a VIOLATION
 * under the default `--indent 4`, which is exactly what the
 * indent-aware test asserts.
 */

int classify(int x)
{
   int rc;

   switch (x) {
      case 1:
         rc = 100;
         break;
      case 2:
         rc = 200;
         break;
      default:
         rc = 0;
         break;
   }

   return rc;
}
