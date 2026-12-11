// C++26 contracts: the second call breaks the precondition.
int average(int total, int count)
    pre (count > 0)
    post (r : r <= total)
{
    return total / count;
}

int main() {
    int ok = average(84, 2);
    return average(ok, 0);
}
