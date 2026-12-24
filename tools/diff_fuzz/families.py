"""The families of tools/diff-fuzz.py: name -> generator and batch size."""
import random

import gen_concept
import gen_coro
import gen_expr
import gen_init
import gen_lambda
import gen_life
import gen_overload
import gen_special


class Family:
    def __init__(self, generate, cases, about):
        self.generate, self.cases, self.about = generate, cases, about


FAMILIES = {
    'overload': Family(gen_overload.generate, 12, 'ranking, conversions, references, templates, deleted and explicit rivals'),
    'concept': Family(gen_concept.generate, 12, 'requires-expressions, SFINAE, ADL, friends, noexcept, construction traits'),
    'init': Family(gen_init.generate, 12, 'list, copy, aggregate, member and base initialization, initializer_list rivals'),
    'special': Family(gen_special.generate, 12, 'partial and explicit specialisations, aliases, computed arguments, partial ordering'),
    'life': Family(gen_life.generate, 12, 'count and order of constructor and destructor calls: temporaries, aggregates, arrays, early exits, exceptions'),
    'lambda': Family(gen_lambda.generate, 12, 'captures by copy, reference and init, nesting, generic lambdas, decltype of captures'),
    'coro': Family(gen_coro.generate, 6, 'suspension between operands, locals, structured bindings, handlers, early destruction'),
    'expr': Family(gen_expr.generate, 12, 'integer conversions, bit-fields, defined order of evaluation, casts next to parentheses, `<`'),
}

# Not in the list a run takes by itself.
SELFTEST = 'selftest'


def batch(family, seed):
    """The cases of a batch: a function of the family and the seed alone."""
    if family == SELFTEST:
        import gen_selftest
        return gen_selftest.cases(seed)
    f = FAMILIES[family]
    return [f.generate(random.Random(f'{family}:{seed}:{i}')) for i in range(f.cases)]
