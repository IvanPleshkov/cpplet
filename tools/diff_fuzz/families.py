"""The families of tools/diff-fuzz.py: name -> generator and batch size."""
import gen_concept
import gen_init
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
}
