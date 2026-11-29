#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
# pylint: disable=bad-indentation, missing-function-docstring
# pylint: disable=bad-indentation

import re


def f(a, b):
   """A docstring

   that spans lines.
   """

   x = some_call(a,
                 b)

   y = other_call(
      a,
      b,
   )

   data = {
      'k': [
         1,
         2,
      ],
   }

   if (a and
       b):

      return x  # a trailing comment
                # under it

   text = '''
  not touched
'''
   return y, data, text


class C:

   def m(self):
      for i in range(3):
         if i:
            continue
